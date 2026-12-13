// Gradient fills (include/stx_skia/gradient_kernels.hpp): shade, cover and
// blend in one pass over each row.
//
// A row is made in chunks of chunk_pixels: the chunk's colours are shaded
// into a buffer on the stack by a function chosen once per gradient for its
// shape, spread and ramp (one span or several: shade_chunk<Shape, Spread,
// bool>), in two passes: the field's places, arithmetic alone, then the
// ramp's lookups, which test only where t falls; then the chunk is blended by
// one of two loops chosen once per row: wholly covered (no coverage plane, a
// clip of whole pixels) or weighted (per-pixel coverage and clip).
//
// A field that does not change along a row (ux and vx both 0: a gradient
// across the rows, as a vertical fill is), or a ramp of one stop, is shaded
// once per row, and a wholly covered row is stored or blended with that one
// colour, chosen once for the row. The wholly covered blend stores an
// opaque colour, keeps the pixel under a transparent one, and blends the
// rest two channels at a time in 16-bit lanes.

#include "stx_skia/gradient_kernels.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

namespace stx_skia::gradient {

namespace {

// Pixels shaded at a time: the chunk's colours stay in the first-level cache
// beside the target row they are blended into.
constexpr std::int64_t chunk_pixels = 256;
// The weight of a wholly covered pixel: coverage 255 times clip 256.
constexpr std::uint32_t full_weight = 65280U;

// The ramp as the shading loop reads it: `steps_per_unit[span]` is
// ramp_steps over the span's width (0 for a span of none), made once per row
// so the loop multiplies rather than divides.
struct RampView final {
    const float* offsets{};
    std::size_t count{};
    const std::uint32_t* samples{};
    std::size_t last_sample{};
    const double* steps_per_unit{};
};

// Two premultiplied words mixed `weight` / 256 of the way from `first` to
// `second`, each channel rounded: (low * (256 - weight) + high * weight +
// 128) >> 8, two channels at a time in 16-bit lanes (the sum stays below
// 65536, so no lane carries into the next).
[[nodiscard]] inline std::uint32_t mix_words(const std::uint32_t first, const std::uint32_t second,
                                             const std::uint32_t weight) noexcept {
    constexpr std::uint32_t lanes = 0x00FF00FFU;
    const std::uint32_t keep = 256U - weight;
    const std::uint32_t even = (((first & lanes) * keep + (second & lanes) * weight + 0x00800080U) >> 8U) & lanes;
    const std::uint32_t odd =
        ((((first >> 8U) & lanes) * keep + ((second >> 8U) & lanes) * weight + 0x00800080U) >> 8U) & lanes;
    return even | (odd << 8U);
}

// The ramp's colour at t (already spread): the first sample at or below the
// first offset (NaN included), the last at or above the last offset, and
// between them the span holding t, its two nearest samples mixed.
[[nodiscard]] inline std::uint32_t ramp_colour(const RampView& ramp, const double t) noexcept {
    if (ramp.count == 1U || !(t > static_cast<double>(ramp.offsets[0]))) return ramp.samples[0];
    if (t >= static_cast<double>(ramp.offsets[ramp.count - 1U])) return ramp.samples[ramp.last_sample];
    // offsets[span] <= t < offsets[span + 1]: the span has width.
    std::size_t span = 0U;
    while (t >= static_cast<double>(ramp.offsets[span + 1U])) ++span;
    const double along = (t - static_cast<double>(ramp.offsets[span])) * ramp.steps_per_unit[span];
    std::uint32_t step = static_cast<std::uint32_t>(along);
    if (step >= ramp_steps) step = ramp_steps - 1U;
    const double rest = along - static_cast<double>(step);
    const std::uint32_t weight = std::min(256U, static_cast<std::uint32_t>(rest * 256.0 + 0.5));
    const std::size_t at = span * (static_cast<std::size_t>(ramp_steps) + 1U) + step;
    const std::uint32_t first = ramp.samples[at];
    const std::uint32_t second = ramp.samples[at + 1U];
    if (first == second) return first;
    return mix_words(first, second, weight);
}

// What a field's place needs that is the same at every pixel, made once
// before a chunk's loop: the focal field's growth 1 - r0, its room
// (1 - r0)^2 - |F|^2 and the room's inverse, r0 the focal radius.
struct FieldConstants final {
    double growth{1.0};
    double room{1.0};
    double room_inverse{1.0};
};

[[nodiscard]] inline FieldConstants field_constants(const Field& field) noexcept {
    FieldConstants constants{};
    constants.growth = 1.0 - field.focus_radius;
    constants.room = constants.growth * constants.growth - (field.focus_u * field.focus_u + field.focus_v * field.focus_v);
    constants.room_inverse = 1.0 / constants.room;
    return constants;
}

template <Shape shape>
[[nodiscard]] inline double position_of(const Field& field, const FieldConstants& constants, const double u,
                                        const double v) noexcept {
    if constexpr (shape == Shape::linear) {
        static_cast<void>(field);
        static_cast<void>(constants);
        static_cast<void>(v);
        return u;
    } else if constexpr (shape == Shape::radial) {
        static_cast<void>(field);
        static_cast<void>(constants);
        return std::sqrt(u * u + v * v);
    } else if constexpr (shape == Shape::conic) {
        static_cast<void>(field);
        static_cast<void>(constants);
        // The turn from +u towards +v in [0, 1), by the polynomial Skia's
        // sweep gradient evaluates (SkRasterPipeline's xy_to_unit_angle,
        // within 3e-5 of a turn): an eighth of the turn from the slope, then
        // folded into its octant.
        const float x = static_cast<float>(std::abs(u));
        const float y = static_cast<float>(std::abs(v));
        const float largest = std::max(x, y);
        if (!(largest > 0.0F)) return 0.0;
        const float slope = std::min(x, y) / largest;
        const float square = slope * slope;
        float turn = slope * (0.15912117063999176025390625F +
                              square * (-5.185396969318389892578125e-2F +
                                        square * (2.476101927459239959716796875e-2F +
                                                  square * (-7.0547382347285747528076171875e-3F))));
        if (x < y) turn = 0.25F - turn;
        if (u < 0.0) turn = 0.5F - turn;
        if (v < 0.0) turn = 1.0F - turn;
        return turn >= 1.0F ? 0.0 : static_cast<double>(turn);
    } else {
        // |d + t F| = r0 + t g with d = (u, v) - F and g = 1 - r0:
        //   t^2 room - 2 t b - (d^2 - r0^2) = 0,
        // room = g^2 - F^2 > 0 and b = d . F - r0 g; the larger root, divided
        // by room as a product with its inverse. With r0 = 0 this is the
        // cone from the focus point. The discriminant is never negative for
        // a focal circle inside the unit circle; rounding is held at 0.
        const double du = u - field.focus_u;
        const double dv = v - field.focus_v;
        const double radius = field.focus_radius;
        const double along = du * field.focus_u + dv * field.focus_v - radius * constants.growth;
        const double squared = du * du + dv * dv - radius * radius;
        const double discriminant = std::max(0.0, along * along + constants.room * squared);
        return (along + std::sqrt(discriminant)) * constants.room_inverse;
    }
}

template <Spread spread>
[[nodiscard]] inline double spread_of(const double t) noexcept {
    if constexpr (spread == Spread::pad) {
        return t;
    } else if constexpr (spread == Spread::repeat) {
        return t - std::floor(t);
    } else {
        const double folded = t - 2.0 * std::floor(t * 0.5);
        return folded > 1.0 ? 2.0 - folded : folded;
    }
}

// A ramp of one span (two stops): no span to find, the same arithmetic
// as ramp_colour.
[[nodiscard]] inline std::uint32_t one_span_colour(const RampView& ramp, const double t) noexcept {
    if (!(t > static_cast<double>(ramp.offsets[0]))) return ramp.samples[0];
    if (t >= static_cast<double>(ramp.offsets[1])) return ramp.samples[ramp.last_sample];
    const double along = (t - static_cast<double>(ramp.offsets[0])) * ramp.steps_per_unit[0];
    std::uint32_t step = static_cast<std::uint32_t>(along);
    if (step >= ramp_steps) step = ramp_steps - 1U;
    const double rest = along - static_cast<double>(step);
    const std::uint32_t weight = std::min(256U, static_cast<std::uint32_t>(rest * 256.0 + 0.5));
    const std::uint32_t first = ramp.samples[step];
    const std::uint32_t second = ramp.samples[step + 1U];
    if (first == second) return first;
    return mix_words(first, second, weight);
}

// The colours of `count` pixels from (x, y) along a row; `places` is room
// for `count` field places.
using ShadeChunk = void (*)(const Field& field, const RampView& ramp, std::int64_t x, std::int64_t y,
                            std::int64_t count, double* places, std::uint32_t* colours);

// Two passes over the chunk: the field's places (arithmetic only, the same
// for every pixel, so the passes of neighbouring pixels overlap and the
// compiler may run them in lanes), then the ramp's lookups. The ramp's
// shape (one span or several) is chosen once, by the template.
template <Shape shape, Spread spread, bool one_span>
void shade_chunk(const Field& field, const RampView& ramp, const std::int64_t x, const std::int64_t y,
                 const std::int64_t count, double* const places, std::uint32_t* const colours) {
    const double centre_y = static_cast<double>(y) + 0.5;
    const double u_row = field.uy * centre_y + field.u0;
    const double v_row = field.vy * centre_y + field.v0;
    const double first_x = static_cast<double>(x) + 0.5;
    const FieldConstants constants = field_constants(field);
    for (std::int64_t index = 0; index < count; ++index) {
        const double centre_x = first_x + static_cast<double>(index);
        const double u = field.ux * centre_x + u_row;
        const double v = field.vx * centre_x + v_row;
        places[index] = spread_of<spread>(position_of<shape>(field, constants, u, v));
    }
    for (std::int64_t index = 0; index < count; ++index) {
        if constexpr (one_span) {
            colours[index] = one_span_colour(ramp, places[index]);
        } else {
            colours[index] = ramp_colour(ramp, places[index]);
        }
    }
}

template <Shape shape, bool one_span>
[[nodiscard]] ShadeChunk shade_for_spread(const Spread spread) noexcept {
    switch (spread) {
    case Spread::pad: return &shade_chunk<shape, Spread::pad, one_span>;
    case Spread::repeat: return &shade_chunk<shape, Spread::repeat, one_span>;
    case Spread::reflect: return &shade_chunk<shape, Spread::reflect, one_span>;
    }
    return &shade_chunk<shape, Spread::pad, one_span>;
}

template <bool one_span>
[[nodiscard]] ShadeChunk shade_for_shape(const Field& field) noexcept {
    switch (field.shape) {
    case Shape::linear: return shade_for_spread<Shape::linear, one_span>(field.spread);
    case Shape::radial: return shade_for_spread<Shape::radial, one_span>(field.spread);
    case Shape::focal: return shade_for_spread<Shape::focal, one_span>(field.spread);
    case Shape::conic: return shade_for_spread<Shape::conic, one_span>(field.spread);
    }
    return shade_for_spread<Shape::linear, one_span>(field.spread);
}

[[nodiscard]] ShadeChunk shade_for(const Field& field, const std::size_t stops) noexcept {
    return stops == 2U ? shade_for_shape<true>(field) : shade_for_shape<false>(field);
}

// Source-over of a coverage-adjusted colour in two pairs of 16-bit lanes.
// own + rounded_quotient_by_255(pixel * (255 - alpha)), kept to a byte, and
// the alpha 255 on an opaque target (`alpha_mask`). An opaque colour gives
// itself. The caller keeps the pixel where the colour is 0.
// Each lane stays below 65536: 255 * 255 + 128 + 254.
[[nodiscard]] inline std::uint32_t over_word(const std::uint32_t colour, const std::uint32_t pixel,
                                             const std::uint32_t alpha_mask) noexcept {
    constexpr std::uint32_t lanes = 0x00FF00FFU;
    constexpr std::uint32_t half = 0x00800080U;
    const std::uint32_t keep = 255U - (colour >> 24U);
    const std::uint32_t even = (pixel & lanes) * keep + half;
    const std::uint32_t odd = ((pixel >> 8U) & lanes) * keep + half;
    const std::uint32_t even_part = ((even + ((even >> 8U) & lanes)) >> 8U) & lanes;
    const std::uint32_t odd_part = ((odd + ((odd >> 8U) & lanes)) >> 8U) & lanes;
    const std::uint32_t even_sum = ((colour & lanes) + even_part) & lanes;
    const std::uint32_t odd_sum = (((colour >> 8U) & lanes) + odd_part) & lanes;
    return even_sum | (odd_sum << 8U) | alpha_mask;
}

// A run of wholly covered pixels, each blended with its colour: one sum
// per pixel, the transparent colour's pixel kept by a select.
inline void blend_covered(std::uint8_t* const pixels, const std::uint32_t* const colours, const std::int64_t count,
                          const bool opaque_target) noexcept {
    const std::uint32_t alpha_mask = opaque_target ? 0xFF000000U : 0U;
    for (std::int64_t index = 0; index < count; ++index) {
        std::uint8_t* const at = pixels + index * 4;
        const std::uint32_t colour = colours[index];
        if ((colour >> 24U) == 255U) {
            std::memcpy(at, &colour, 4U);
        } else if (colour != 0U) {
            std::uint32_t pixel = 0U;
            std::memcpy(&pixel, at, 4U);
            const std::uint32_t blended = over_word(colour, pixel, alpha_mask);
            std::memcpy(at, &blended, 4U);
        }
    }
}

// A run of wholly covered pixels of one colour: stored when it is opaque,
// nothing when it is transparent, else blended, chosen once for the run.
inline void blend_constant(std::uint8_t* const pixels, const std::uint32_t colour, const std::int64_t count,
                           const bool opaque_target) noexcept {
    if ((colour >> 24U) == 255U) {
        for (std::int64_t index = 0; index < count; ++index) std::memcpy(pixels + index * 4, &colour, 4U);
        return;
    }
    if (colour == 0U) return;
    const std::uint32_t alpha_mask = opaque_target ? 0xFF000000U : 0U;
    for (std::int64_t index = 0; index < count; ++index) {
        std::uint8_t* const at = pixels + index * 4;
        std::uint32_t pixel = 0U;
        std::memcpy(&pixel, at, 4U);
        const std::uint32_t blended = over_word(colour, pixel, alpha_mask);
        std::memcpy(at, &blended, 4U);
    }
}

[[nodiscard]] bool finite_field(const Field& field) noexcept {
    const std::array<double, 9> numbers{field.ux, field.uy, field.u0,      field.vx,          field.vy,
                                        field.v0, field.focus_u, field.focus_v, field.focus_radius};
    for (const double number : numbers) {
        if (!std::isfinite(number)) return false;
    }
    if (field.shape == Shape::focal) {
        // |F| + r0 < 1: the focal circle strictly inside the unit circle.
        const double growth = 1.0 - field.focus_radius;
        if (!(field.focus_radius >= 0.0) || !(growth > 0.0) ||
            !(field.focus_u * field.focus_u + field.focus_v * field.focus_v < growth * growth)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool valid_ramp(const Ramp& ramp) noexcept {
    const std::size_t count = ramp.offsets.size();
    if (count == 0U || count > maximum_stops || ramp.samples.size() != ramp_sample_count(count)) return false;
    float previous = 0.0F;
    for (const float offset : ramp.offsets) {
        if (!std::isfinite(offset) || offset < previous || offset > 1.0F) return false;
        previous = offset;
    }
    return true;
}

[[nodiscard]] bool valid_coverage(const blit::CoverageSource& coverage) noexcept {
    if (coverage.pixels.empty()) return true;
    if (coverage.width == 0U || coverage.height == 0U || coverage.width > blit::maximum_extent ||
        coverage.height > blit::maximum_extent || coverage.row_bytes < coverage.width) {
        return false;
    }
    constexpr std::int64_t limit = std::numeric_limits<std::int64_t>::max();
    if (coverage.left > limit - coverage.width || coverage.top > limit - coverage.height) return false;
    return coverage.pixels.size() >= coverage.width &&
           coverage.height - 1U <= (coverage.pixels.size() - coverage.width) / coverage.row_bytes;
}

[[nodiscard]] bool valid_row(const blit::BlitTarget& target, const GradientRow& row) noexcept {
    const blit::PixelRect& area = row.area;
    if (area.right < area.left || area.bottom < area.top) return false;
    if (area.left < 0 || area.top < 0 || area.right > static_cast<std::int64_t>(target.width) ||
        area.bottom > static_cast<std::int64_t>(target.height)) {
        return false;
    }
    return finite_field(row.field) && valid_ramp(row.ramp) && valid_coverage(row.coverage);
}

[[nodiscard]] bool valid_clip(const blit::BlitClip& clip) noexcept {
    if (!clip.mask) return true;
    const blit::CoverageClipView& mask = *clip.mask;
    return mask.coverage.size() >= static_cast<std::size_t>(mask.width) * mask.height;
}

// Whether every pixel the clip reaches it reaches whole: a rectangle on whole
// pixels with no rounded clip or mask.
[[nodiscard]] bool whole_pixel_clip(const blit::BlitClip& clip) noexcept {
    const blit::FixedRect& rect = clip.rect;
    return !clip.rounded && !clip.mask && rect.left % blit::fixed_unit == 0 && rect.top % blit::fixed_unit == 0 &&
           rect.right % blit::fixed_unit == 0 && rect.bottom % blit::fixed_unit == 0;
}

// A zero result preserves even a destination whose high byte is unused.
inline void composite(std::uint8_t* pixel, std::uint32_t src, std::uint32_t alpha_mask) noexcept {
    std::uint32_t dest{};
    std::memcpy(&dest, pixel, 4U);
    const std::uint32_t out = src == 0U ? dest : over_word(src, dest, alpha_mask);
    std::memcpy(pixel, &out, 4U);
}

// The clip and source coverage are independent of the gradient. Evaluate
// the clip once per span through the blitter's interior/edge split. A null
// mask denotes an entire source row at full coverage.
void blend_span(std::uint8_t* pixels, const std::uint32_t* colours, const std::uint8_t* mask,
                const blit::BlitClip& clip, bool whole, std::int64_t x, std::int64_t y,
                std::int64_t count, bool opaque) noexcept {
    std::array<std::uint16_t, chunk_pixels> weights;
    if (whole && mask == nullptr) {
        blend_covered(pixels, colours, count, opaque);
        return;
    }
    if (!whole) {
        const blit::CoverageBounds bounds{x, y, static_cast<std::uint32_t>(count), 1U};
        if (!blit::write_clip_coverage(clip, bounds, weights)) { return; }
    }
    const std::uint32_t alpha_mask = opaque ? 0xff000000U : 0U;
    if (mask == nullptr) {
        // With full source coverage the factor 255 cancels. Apply the
        // 0..256 clip in pairs of channels. 255*256+128 fits in a lane.
        constexpr std::uint32_t lanes = 0x00ff00ffU;
        constexpr std::uint32_t half = 0x00800080U;
        for (std::int64_t i = 0; i < count; ++i) {
            const std::uint32_t weight = weights[static_cast<std::size_t>(i)];
            const std::uint32_t colour = colours[i];
            const std::uint32_t even = (colour & lanes) * weight + half;
            const std::uint32_t odd = ((colour >> 8U) & lanes) * weight + half;
            const std::uint32_t src = ((even >> 8U) & lanes) | (odd & 0xff00ff00U);
            composite(pixels + i * 4, src, alpha_mask);
        }
        return;
    }
    if (whole) {
        // With no fractional clip, the common factor 256 cancels.
        // Scale two channels at once with the same exact /255 rounding
        // as over_word. Do not change the alpha of a skipped pixel.
        constexpr std::uint32_t lanes = 0x00ff00ffU;
        constexpr std::uint32_t half = 0x00800080U;
        for (std::int64_t i = 0; i < count; ++i) {
            const std::uint32_t colour = colours[i];
            const std::uint32_t even = (colour & lanes) * mask[i] + half;
            const std::uint32_t odd = ((colour >> 8U) & lanes) * mask[i] + half;
            const std::uint32_t low = ((even + ((even >> 8U) & lanes)) >> 8U) & lanes;
            const std::uint32_t high = (odd + ((odd >> 8U) & lanes)) & 0xff00ff00U;
            const std::uint32_t src = low | high;
            composite(pixels + i * 4, src, alpha_mask);
        }
        return;
    }
    // Both masks contribute. Round their combined weight only once.
    for (std::int64_t i = 0; i < count; ++i) {
        const std::uint32_t weight = mask[i] * weights[static_cast<std::size_t>(i)];
        const std::uint32_t colour = colours[i];
        std::uint32_t src = 0;
        for (std::uint32_t shift = 0; shift < 32; shift += 8) {
            const std::uint32_t channel = (colour >> shift) & 255U;
            src |= ((channel * weight + full_weight / 2U) / full_weight) << shift;
        }
        composite(pixels + i * 4, src, alpha_mask);
    }
}

void draw_row(const blit::BlitTarget& target, const blit::BlitClip& clip, const GradientRow& row) {
    blit::PixelRect area = row.area;
    const bool whole_clip = whole_pixel_clip(clip);
    if (whole_clip) {
        area.left = std::max(area.left, clip.rect.left / blit::fixed_unit);
        area.top = std::max(area.top, clip.rect.top / blit::fixed_unit);
        area.right = std::min(area.right, clip.rect.right / blit::fixed_unit);
        area.bottom = std::min(area.bottom, clip.rect.bottom / blit::fixed_unit);
    }
    const bool covered = row.coverage.pixels.empty();
    if (covered) {
        // The coverage's bounds limit nothing; a plane limits the area to it.
    } else {
        area.left = std::max(area.left, row.coverage.left);
        area.top = std::max(area.top, row.coverage.top);
        area.right = std::min(area.right, row.coverage.left + static_cast<std::int64_t>(row.coverage.width));
        area.bottom = std::min(area.bottom, row.coverage.top + static_cast<std::int64_t>(row.coverage.height));
    }
    if (area.right <= area.left || area.bottom <= area.top) return;
    // Left uninitialised past the spans: no span beyond them is read.
    std::array<double, maximum_stops> steps_per_unit;
    steps_per_unit[0] = 0.0;
    for (std::size_t span = 0U; span + 1U < row.ramp.offsets.size(); ++span) {
        const double width = static_cast<double>(row.ramp.offsets[span + 1U]) - static_cast<double>(row.ramp.offsets[span]);
        steps_per_unit[span] = width > 0.0 ? static_cast<double>(ramp_steps) / width : 0.0;
    }
    const RampView ramp{row.ramp.offsets.data(), row.ramp.offsets.size(), row.ramp.samples.data(),
                        row.ramp.samples.size() - 1U, steps_per_unit.data()};
    const ShadeChunk shade = shade_for(row.field, row.ramp.offsets.size());
    // A constant row needs only the colour at its first pixel.
    // Linear position uses only u, even when v varies.
    const bool linear = row.field.shape == Shape::linear;
    const bool across = row.field.ux == 0.0 && (linear || row.field.vx == 0.0);
    const bool constant = across || row.ramp.offsets.size() == 1U;
    // Left uninitialised: each chunk's shading writes what it reads.
    std::array<std::uint32_t, chunk_pixels> colours;
    std::array<double, chunk_pixels> places;
    // Keep the same chunk boundaries and sample coordinates. When the
    // field is invariant down the column, shade once and reuse the chunk.
    // Destination pixels still belong to individual rows.
    const bool down = row.field.uy == 0.0 && (linear || row.field.vy == 0.0);
    if (down && !constant && (!covered || !whole_clip) && area.bottom - area.top > 1) {
        for (std::int64_t x = area.left; x < area.right; x += chunk_pixels) {
            const std::int64_t count = std::min(chunk_pixels, area.right - x);
            shade(row.field, ramp, x, area.top, count, places.data(), colours.data());
            for (std::int64_t y = area.top; y < area.bottom; ++y) {
                const std::uint8_t* const mask = covered ? nullptr :
                    row.coverage.pixels.data() + static_cast<std::size_t>(y - row.coverage.top) * row.coverage.row_bytes +
                    static_cast<std::size_t>(x - row.coverage.left);
                std::uint8_t* const pixels = target.pixels + static_cast<std::size_t>(y) * target.row_bytes + x * 4;
                blend_span(pixels, colours.data(), mask, clip, whole_clip, x, y, count, target.opaque);
            }
        }
        return;
    }
    if (down && !constant && covered && whole_clip && area.bottom - area.top > 1) {
        for (std::int64_t x = area.left; x < area.right; x += chunk_pixels) {
            const std::int64_t count = std::min(chunk_pixels, area.right - x);
            shade(row.field, ramp, x, area.top, count, places.data(), colours.data());
            // Classify once per chunk. Opaque spans overwrite without a
            // read. For partial alpha throughout, the inner loop needs
            // neither a transparency test nor an opaque branch.
            std::uint32_t least = 0xffffffffU;
            std::uint32_t most = 0U;
            for (std::int64_t index = 0; index < count; ++index) {
                const std::uint32_t colour = colours[static_cast<std::size_t>(index)];
                least = std::min(least, colour);
                most = std::max(most, colour);
            }
            if (most == 0U) continue;
            const std::uint32_t alpha_mask = target.opaque ? 0xff000000U : 0U;
            for (std::int64_t y = area.top; y < area.bottom; ++y) {
                std::uint8_t* const line = target.pixels + static_cast<std::size_t>(y) * target.row_bytes;
                std::uint8_t* const pixels = line + static_cast<std::size_t>(x) * 4U;
                if ((least >> 24U) == 255U) {
                    std::memcpy(pixels, colours.data(), static_cast<std::size_t>(count) * 4U);
                } else if (least != 0U && (most >> 24U) < 255U) {
                    for (std::int64_t index = 0; index < count; ++index) {
                        std::uint8_t* const at = pixels + index * 4;
                        std::uint32_t pixel = 0U;
                        std::memcpy(&pixel, at, 4U);
                        const std::uint32_t colour = colours[static_cast<std::size_t>(index)];
                        const std::uint32_t blended = over_word(colour, pixel, alpha_mask);
                        std::memcpy(at, &blended, 4U);
                    }
                } else {
                    blend_covered(pixels, colours.data(), count, target.opaque);
                }
            }
        }
        return;
    }
    for (std::int64_t y = area.top; y < area.bottom; ++y) {
        std::uint8_t* const line = target.pixels + static_cast<std::size_t>(y) * target.row_bytes;
        // The plane's row, once per row: the area lies within the plane.
        const std::uint8_t* const coverage_row =
            covered ? nullptr
                    : row.coverage.pixels.data() + static_cast<std::size_t>(y - row.coverage.top) * row.coverage.row_bytes;
        if (constant) {
            shade(row.field, ramp, area.left, y, 1, places.data(), colours.data());
            if (covered && whole_clip) {
                blend_constant(line + static_cast<std::size_t>(area.left) * 4U, colours[0], area.right - area.left,
                               target.opaque);
                continue;
            }
            std::fill(colours.begin() + 1, colours.end(), colours[0]);
        }
        for (std::int64_t x = area.left; x < area.right; x += chunk_pixels) {
            const std::int64_t count = std::min(chunk_pixels, area.right - x);
            if (!constant) shade(row.field, ramp, x, y, count, places.data(), colours.data());
            std::uint8_t* const pixels = line + static_cast<std::size_t>(x) * 4U;
            const std::uint8_t* const mask = covered ? nullptr :
                coverage_row + static_cast<std::size_t>(x - row.coverage.left);
            blend_span(pixels, colours.data(), mask, clip, whole_clip, x, y, count, target.opaque);
        }
    }
}

} // namespace

double field_position(const Field& field, const double u, const double v) noexcept {
    switch (field.shape) {
    case Shape::linear: return position_of<Shape::linear>(field, field_constants(field), u, v);
    case Shape::radial: return position_of<Shape::radial>(field, field_constants(field), u, v);
    case Shape::focal: return position_of<Shape::focal>(field, field_constants(field), u, v);
    case Shape::conic: return position_of<Shape::conic>(field, field_constants(field), u, v);
    }
    return 0.0;
}

blit::BlitStatus fill_gradient(const blit::BlitTarget& target, const blit::BlitClip& clip,
                               const std::span<const GradientRow> rows) noexcept {
    if (!blit::valid_target(target) || !valid_clip(clip)) return blit::BlitStatus::invalid_geometry;
    for (const GradientRow& row : rows) {
        if (!valid_row(target, row)) return blit::BlitStatus::invalid_geometry;
    }
    for (const GradientRow& row : rows) draw_row(target, clip, row);
    return blit::BlitStatus::success;
}

}  // namespace stx_skia::gradient
