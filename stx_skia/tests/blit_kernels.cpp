// stx_skia's blitters (include/stx_skia/blit_kernels.hpp) against the
// compositor functions they came from: GUI.Forms' composite_text_coverage,
// composite_part_raster, text_clip_coverage, rasterize_clip_mask and
// intersect_clip_mask (src/core/text/composite at gui_forms 8463af80f).
//
// The reference below is those functions' per-pixel path, copied with the
// GUI.Forms types replaced by this library's: every pixel of the target is
// weighted by the clip's coverage and blended by the compositor's per-pixel
// arithmetic, with no interior, no bands and no block kernels. The compositor
// proves its block kernels equal to that path (part_composite_tests), so a
// blitter that matches it byte for byte matches the compositor. The store and
// the scaled and affine forms that are new are checked against the same
// per-pixel arithmetic and against the forms they reduce to.
//
// Every case draws over the same random premultiplied background (row
// padding included, so a write past a row shows) on a target that keeps
// alpha and on an opaque one, under clips of every kind: whole pixels, a
// fractional rectangle, a rounded rectangle, nested rounded rectangles and a
// shaped clip's coverage. A difference prints the blitter, the case, the
// first differing byte and the two values, and fails the program.

#include "stx_skia/blit_kernels.hpp"

#include "differential_corpus.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

namespace blit = stx_skia::blit;

namespace {

constexpr std::uint32_t surface_width = 72U;
constexpr std::uint32_t surface_height = 56U;
constexpr std::size_t surface_row_bytes = static_cast<std::size_t>(surface_width) * 4U + 16U;
constexpr std::size_t surface_bytes = surface_row_bytes * surface_height;
constexpr std::size_t cases_per_blitter = 1200U;

// ---------------------------------------------------------------------------
// The reference: the compositor's per-pixel path.

namespace reference {

constexpr std::int64_t unit = 256;
constexpr std::int64_t half_unit = 128;
constexpr std::int64_t radius_limit = 4096 * unit;

struct FixedRect {
    std::int64_t left{};
    std::int64_t top{};
    std::int64_t right{};
    std::int64_t bottom{};
};

struct Clip {
    FixedRect rect{};
    bool rounded{};
    FixedRect rounded_rect{};
    std::int64_t radius{};
    bool outer_rounded{};
    FixedRect outer_rounded_rect{};
    std::int64_t outer_radius{};
    bool masked{};
    blit::CoverageClipView mask{};
};

FixedRect fixed_rect(const blit::ClipArea& area) {
    FixedRect result{};
    result.left = std::llround(area.x * 256.0);
    result.top = std::llround(area.y * 256.0);
    result.right = std::llround((area.x + area.width) * 256.0);
    result.bottom = std::llround((area.y + area.height) * 256.0);
    return result;
}

std::int64_t span_coverage(const std::int64_t start, const std::int64_t low, const std::int64_t high) {
    const std::int64_t covered = std::min(high, start + unit) - std::max(low, start);
    return std::clamp<std::int64_t>(covered, 0, unit);
}

std::int64_t area_coverage(const FixedRect rect, const std::int64_t x, const std::int64_t y) {
    const std::int64_t horizontal = span_coverage(x * unit, rect.left, rect.right);
    const std::int64_t vertical = span_coverage(y * unit, rect.top, rect.bottom);
    return (horizontal * vertical + half_unit) / unit;
}

std::uint64_t integer_sqrt(std::uint64_t value) {
    std::uint64_t result = 0U;
    std::uint64_t bit = std::uint64_t{1} << 62U;
    while (bit > value) bit >>= 2U;
    while (bit != 0U) {
        if (value >= result + bit) {
            value -= result + bit;
            result = (result >> 1U) + bit;
        } else {
            result >>= 1U;
        }
        bit >>= 2U;
    }
    return result;
}

std::int64_t corner_coverage(const std::int64_t centre_x, const std::int64_t centre_y, const std::int64_t corner_x,
                             const std::int64_t corner_y, const std::int64_t radius) {
    const std::int64_t dx = centre_x - corner_x;
    const std::int64_t dy = centre_y - corner_y;
    const std::uint64_t squared = static_cast<std::uint64_t>(dx * dx) + static_cast<std::uint64_t>(dy * dy);
    const std::int64_t distance = static_cast<std::int64_t>(integer_sqrt(squared));
    return std::clamp<std::int64_t>(half_unit - (distance - radius), 0, unit);
}

std::int64_t rounded_coverage(const FixedRect rect, const std::int64_t radius, const std::int64_t x,
                              const std::int64_t y) {
    const std::int64_t area = area_coverage(rect, x, y);
    if (area == 0 || radius == 0) return area;
    const std::int64_t centre_x = x * unit + half_unit;
    const std::int64_t centre_y = y * unit + half_unit;
    const std::int64_t inner_left = rect.left + radius;
    const std::int64_t inner_top = rect.top + radius;
    const std::int64_t inner_right = rect.right - radius;
    const std::int64_t inner_bottom = rect.bottom - radius;
    std::int64_t corner_x = 0;
    std::int64_t corner_y = 0;
    bool corner = false;
    if (centre_x < inner_left && centre_y < inner_top) {
        corner_x = inner_left;
        corner_y = inner_top;
        corner = true;
    } else if (centre_x > inner_right && centre_y < inner_top) {
        corner_x = inner_right;
        corner_y = inner_top;
        corner = true;
    } else if (centre_x < inner_left && centre_y > inner_bottom) {
        corner_x = inner_left;
        corner_y = inner_bottom;
        corner = true;
    } else if (centre_x > inner_right && centre_y > inner_bottom) {
        corner_x = inner_right;
        corner_y = inner_bottom;
        corner = true;
    }
    if (!corner) return area;
    return std::min(area, corner_coverage(centre_x, centre_y, corner_x, corner_y, radius));
}

std::int64_t prepared_radius(const FixedRect rect, const double radius) {
    const std::int64_t width = rect.right - rect.left;
    const std::int64_t height = rect.bottom - rect.top;
    const std::int64_t requested = std::llround(radius * 256.0);
    return std::clamp<std::int64_t>(requested, 0, std::min({width / 2, height / 2, radius_limit}));
}

Clip prepare_clip(const blit::ClipShape& shape) {
    Clip clip{};
    clip.rect = fixed_rect(shape.rect);
    clip.rounded = shape.rounded.has_value();
    if (clip.rounded) {
        clip.rounded_rect = fixed_rect((*shape.rounded).area);
        clip.radius = prepared_radius(clip.rounded_rect, (*shape.rounded).radius);
    }
    clip.outer_rounded = clip.rounded && shape.outer_rounded.has_value();
    if (clip.outer_rounded) {
        clip.outer_rounded_rect = fixed_rect((*shape.outer_rounded).area);
        clip.outer_radius = prepared_radius(clip.outer_rounded_rect, (*shape.outer_rounded).radius);
    }
    clip.masked = shape.mask.has_value();
    if (clip.masked) clip.mask = *shape.mask;
    return clip;
}

std::int64_t mask_coverage(const blit::CoverageClipView& mask, const std::int64_t x, const std::int64_t y) {
    const std::int64_t column = x - mask.left;
    const std::int64_t row = y - mask.top;
    if (column < 0 || row < 0 || column >= static_cast<std::int64_t>(mask.width) ||
        row >= static_cast<std::int64_t>(mask.height)) {
        return 0;
    }
    const std::int64_t entry = mask.coverage[static_cast<std::size_t>(row) * mask.width + static_cast<std::size_t>(column)];
    return std::min(entry, unit);
}

std::int64_t clip_coverage(const Clip& clip, const std::int64_t x, const std::int64_t y) {
    std::int64_t combined = area_coverage(clip.rect, x, y);
    if (combined != 0 && clip.rounded) {
        combined = (combined * rounded_coverage(clip.rounded_rect, clip.radius, x, y) + half_unit) / unit;
        if (combined != 0 && clip.outer_rounded) {
            combined = (combined * rounded_coverage(clip.outer_rounded_rect, clip.outer_radius, x, y) + half_unit) /
                       unit;
        }
    }
    if (combined != 0 && clip.masked) combined = (combined * mask_coverage(clip.mask, x, y) + half_unit) / unit;
    return combined;
}

std::uint32_t quotient_255(const std::uint32_t value) {
    return (value + 127U) / 255U;
}

std::uint32_t load(const std::uint8_t* bytes) {
    std::uint32_t word = 0U;
    std::memcpy(&word, bytes, sizeof(word));
    return word;
}

void store_word(std::uint8_t* bytes, const std::uint32_t word) {
    std::memcpy(bytes, &word, sizeof(word));
}

std::uint32_t channel(const std::uint32_t word, const std::uint32_t shift) {
    return (word >> shift) & 255U;
}

std::uint32_t join(const std::uint32_t red, const std::uint32_t green, const std::uint32_t blue,
                   const std::uint32_t alpha) {
    return (red << 16U) | (green << 8U) | blue | (alpha << 24U);
}

// composite_text_coverage's blend_text_pixel.
struct TextBlend {
    std::uint32_t red{};
    std::uint32_t green{};
    std::uint32_t blue{};
    std::uint32_t alpha{};
    std::uint64_t colour_alpha{};
    bool opaque{};
};

TextBlend text_blend(const blit::StraightColour colour, const blit::CoverageMode mode, const bool opaque) {
    TextBlend blend{};
    const bool source = mode == blit::CoverageMode::source;
    blend.colour_alpha = source ? 255U : colour.alpha;
    blend.red = colour.red;
    blend.green = colour.green;
    blend.blue = colour.blue;
    blend.alpha = 255U;
    if (source) {
        blend.red = quotient_255(colour.red * static_cast<std::uint32_t>(colour.alpha));
        blend.green = quotient_255(colour.green * static_cast<std::uint32_t>(colour.alpha));
        blend.blue = quotient_255(colour.blue * static_cast<std::uint32_t>(colour.alpha));
        blend.alpha = colour.alpha;
    }
    blend.opaque = opaque;
    return blend;
}

std::uint32_t blend_channel(const std::uint32_t source, const std::uint32_t destination, const std::uint32_t alpha) {
    return quotient_255(source * alpha + destination * (255U - alpha));
}

void blend_text_pixel(std::uint8_t* pixel, const TextBlend& blend, const std::uint32_t alpha) {
    const std::uint32_t previous = load(pixel);
    const std::uint32_t red = blend_channel(blend.red, channel(previous, 16U), alpha);
    const std::uint32_t green = blend_channel(blend.green, channel(previous, 8U), alpha);
    const std::uint32_t blue = blend_channel(blend.blue, channel(previous, 0U), alpha);
    std::uint32_t result_alpha = 255U;
    if (!blend.opaque) result_alpha = blend_channel(blend.alpha, channel(previous, 24U), alpha);
    store_word(pixel, join(red, green, blue, result_alpha));
}

// composite_part_raster's blend_part_pixel and its helpers.
std::uint32_t weighted(const std::uint64_t value, const std::uint64_t weight) {
    return static_cast<std::uint32_t>((value * weight + 32640U) / 65280U);
}

std::uint32_t straight_fraction(const std::uint32_t value, const std::uint32_t alpha) {
    const std::uint64_t scaled = (static_cast<std::uint64_t>(value) * 65536U + alpha / 2U) / alpha;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(scaled, 65536U));
}

std::int64_t separable_term(const std::int64_t s, const std::int64_t a, const std::int64_t d, const std::int64_t b,
                            const blit::Blend blend) {
    const std::int64_t sb = s * b;
    const std::int64_t da = d * a;
    const std::int64_t both = a * b;
    switch (blend) {
    case blit::Blend::darken: return std::min(sb, da);
    case blit::Blend::lighten: return std::max(sb, da);
    case blit::Blend::difference: return sb > da ? sb - da : da - sb;
    case blit::Blend::exclusion: return sb + da - 2 * s * d;
    case blit::Blend::hard_light:
    case blit::Blend::overlay: {
        const bool lower = blend == blit::Blend::hard_light ? 2 * s <= a : 2 * d <= b;
        if (lower) return 2 * s * d;
        return both - 2 * (b - d) * (a - s);
    }
    case blit::Blend::color_dodge: {
        if (d == 0) return 0;
        if (s >= a) return both;
        const std::int64_t room = a - s;
        return std::min(both, (d * a * a + room / 2) / room);
    }
    case blit::Blend::color_burn: {
        if (d >= b) return both;
        if (s == 0) return 0;
        return both - std::min(both, ((b - d) * a * a + s / 2) / s);
    }
    case blit::Blend::soft_light: {
        if (a == 0 || b == 0) return 0;
        const std::uint32_t backdrop = straight_fraction(static_cast<std::uint32_t>(d), static_cast<std::uint32_t>(b));
        const std::uint32_t straight = straight_fraction(static_cast<std::uint32_t>(s), static_cast<std::uint32_t>(a));
        const std::int64_t term = static_cast<std::int64_t>(blit::soft_light_term(backdrop, straight));
        return (both * term + 32768) >> 16;
    }
    default: break;
    }
    return s * d;
}

std::uint32_t separable_channel(const std::uint32_t s, const std::uint32_t a, const std::uint32_t d,
                                const std::uint32_t b, const blit::Blend blend) {
    const std::uint32_t product = s * d;
    if (blend == blit::Blend::screen) return std::min(255U, s + d - (product + 127U) / 255U);
    std::int64_t term = product;
    if (blend != blit::Blend::multiply) term = separable_term(s, a, d, b, blend);
    const std::int64_t kept = static_cast<std::int64_t>(s * (255U - b)) + static_cast<std::int64_t>(d * (255U - a)) +
                              term;
    const std::int64_t joined = (std::max<std::int64_t>(kept, 0) + 127) / 255;
    return static_cast<std::uint32_t>(std::min<std::int64_t>(joined, 255));
}

void blend_part_pixel(std::uint8_t* pixel, const std::array<std::uint64_t, 4>& colour, const std::uint64_t weight,
                      const bool opaque, const blit::Blend blend) {
    const std::uint32_t previous = load(pixel);
    if (blend == blit::Blend::copy) {
        const std::uint64_t kept = 65280U - weight;
        const std::uint32_t red = std::min(255U, weighted(colour[0], weight) + weighted(channel(previous, 16U), kept));
        const std::uint32_t green = std::min(255U, weighted(colour[1], weight) + weighted(channel(previous, 8U), kept));
        const std::uint32_t blue = std::min(255U, weighted(colour[2], weight) + weighted(channel(previous, 0U), kept));
        std::uint32_t alpha = 255U;
        if (!opaque) alpha = std::min(255U, weighted(colour[3], weight) + weighted(channel(previous, 24U), kept));
        store_word(pixel, join(red, green, blue, alpha));
        return;
    }
    const std::uint32_t alpha = weighted(colour[3], weight);
    if (alpha == 0U) return;
    const std::uint32_t red = weighted(colour[0], weight);
    const std::uint32_t green = weighted(colour[1], weight);
    const std::uint32_t blue = weighted(colour[2], weight);
    const bool separable =
        blend != blit::Blend::source_over && blend != blit::Blend::plus && blend != blit::Blend::copy;
    if (separable) {
        const std::uint32_t b = channel(previous, 24U);
        const std::uint32_t out_red = separable_channel(red, alpha, channel(previous, 16U), b, blend);
        const std::uint32_t out_green = separable_channel(green, alpha, channel(previous, 8U), b, blend);
        const std::uint32_t out_blue = separable_channel(blue, alpha, channel(previous, 0U), b, blend);
        std::uint32_t out_alpha = 255U;
        if (!opaque) out_alpha = std::min(255U, alpha + b - (alpha * b + 127U) / 255U);
        store_word(pixel, join(out_red, out_green, out_blue, out_alpha));
        return;
    }
    if (blend == blit::Blend::plus) {
        std::uint32_t out_alpha = 255U;
        if (!opaque) out_alpha = std::min(255U, alpha + channel(previous, 24U));
        store_word(pixel, join(std::min(255U, red + channel(previous, 16U)), std::min(255U, green + channel(previous, 8U)),
                               std::min(255U, blue + channel(previous, 0U)), out_alpha));
        return;
    }
    const std::uint32_t remaining = 255U - alpha;
    const std::uint32_t out_red = std::min(255U, red + quotient_255(channel(previous, 16U) * remaining));
    const std::uint32_t out_green = std::min(255U, green + quotient_255(channel(previous, 8U) * remaining));
    const std::uint32_t out_blue = std::min(255U, blue + quotient_255(channel(previous, 0U) * remaining));
    std::uint32_t out_alpha = 255U;
    if (!opaque) out_alpha = std::min(255U, alpha + quotient_255(channel(previous, 24U) * remaining));
    store_word(pixel, join(out_red, out_green, out_blue, out_alpha));
}

std::uint8_t* pixel_at(std::vector<std::uint8_t>& surface, const std::int64_t x, const std::int64_t y) {
    return surface.data() + static_cast<std::size_t>(y) * surface_row_bytes + static_cast<std::size_t>(x) * 4U;
}

// composite_text_coverage, pixel by pixel.
void coverage(std::vector<std::uint8_t>& surface, const bool opaque, const Clip& clip, const blit::CoverageRow& row) {
    const blit::CoverageSource& source = row.coverage;
    const bool replace = row.mode == blit::CoverageMode::source;
    if (source.width == 0U || source.height == 0U || (row.colour.alpha == 0U && !replace)) return;
    const TextBlend blend = text_blend(row.colour, row.mode, opaque);
    for (std::int64_t y = 0; y < static_cast<std::int64_t>(surface_height); ++y) {
        for (std::int64_t x = 0; x < static_cast<std::int64_t>(surface_width); ++x) {
            const std::int64_t column = x - source.left;
            const std::int64_t line = y - source.top;
            if (column < 0 || line < 0 || column >= static_cast<std::int64_t>(source.width) ||
                line >= static_cast<std::int64_t>(source.height)) {
                continue;
            }
            const std::uint64_t value =
                source.pixels[static_cast<std::size_t>(line) * source.row_bytes + static_cast<std::size_t>(column)];
            if (value == 0U) continue;
            const std::uint64_t clipped = static_cast<std::uint64_t>(clip_coverage(clip, x, y));
            if (clipped == 0U) continue;
            const std::uint32_t alpha = static_cast<std::uint32_t>((value * blend.colour_alpha * clipped + 32640U) / 65280U);
            if (alpha == 0U) continue;
            blend_text_pixel(pixel_at(surface, x, y), blend, alpha);
        }
    }
}

std::array<std::uint64_t, 4> texel_colour(const blit::PixelSource& source, const std::int64_t x, const std::int64_t y) {
    std::array<std::uint64_t, 4> colour{};
    if (x < 0 || y < 0 || x >= static_cast<std::int64_t>(source.width) || y >= static_cast<std::int64_t>(source.height)) {
        return colour;
    }
    const std::size_t offset = static_cast<std::size_t>(y) * source.row_bytes + static_cast<std::size_t>(x) * 4U;
    colour = {source.pixels[offset + 2U], source.pixels[offset + 1U], source.pixels[offset + 0U],
              source.pixels[offset + 3U]};
    return colour;
}

// composite_part_raster unscaled, pixel by pixel.
void pixels(std::vector<std::uint8_t>& surface, const bool opaque, const Clip& clip, const blit::PixelsRow& row) {
    const blit::PixelSource& source = row.source;
    if (source.width == 0U || source.height == 0U || row.opacity == 0U) return;
    for (std::int64_t y = 0; y < static_cast<std::int64_t>(surface_height); ++y) {
        for (std::int64_t x = 0; x < static_cast<std::int64_t>(surface_width); ++x) {
            const std::int64_t column = x - row.left;
            const std::int64_t line = y - row.top;
            if (column < 0 || line < 0 || column >= static_cast<std::int64_t>(source.width) ||
                line >= static_cast<std::int64_t>(source.height)) {
                continue;
            }
            const std::array<std::uint64_t, 4> colour = texel_colour(source, column, line);
            if (row.blend != blit::Blend::copy && colour[3] == 0U) continue;
            const std::uint64_t clipped = static_cast<std::uint64_t>(clip_coverage(clip, x, y));
            if (clipped == 0U) continue;
            blend_part_pixel(pixel_at(surface, x, y), colour, row.opacity * clipped, opaque, row.blend);
        }
    }
}

std::int64_t sample_position(const std::int64_t shown, const std::uint32_t source_length,
                             const std::uint32_t shown_length) {
    const std::int64_t numerator = (2 * shown + 1) * static_cast<std::int64_t>(source_length) * 256;
    return numerator / (2 * static_cast<std::int64_t>(shown_length)) - 128;
}

// composite_part_raster scaled, pixel by pixel.
void scaled(std::vector<std::uint8_t>& surface, const bool opaque, const Clip& clip, const blit::ScaledPixelsRow& row) {
    const blit::PixelSource& source = row.source;
    if (source.width == 0U || source.height == 0U || row.opacity == 0U) return;
    const std::uint32_t shown_width = row.shown_width != 0U ? row.shown_width : source.width;
    const std::uint32_t shown_height = row.shown_height != 0U ? row.shown_height : source.height;
    for (std::int64_t y = 0; y < static_cast<std::int64_t>(surface_height); ++y) {
        for (std::int64_t x = 0; x < static_cast<std::int64_t>(surface_width); ++x) {
            const std::int64_t column = x - row.left;
            const std::int64_t line = y - row.top;
            if (column < 0 || line < 0 || column >= static_cast<std::int64_t>(shown_width) ||
                line >= static_cast<std::int64_t>(shown_height)) {
                continue;
            }
            const std::uint64_t clipped = static_cast<std::uint64_t>(clip_coverage(clip, x, y));
            if (clipped == 0U) continue;
            const std::int64_t across = sample_position(column, source.width, shown_width);
            const std::int64_t down = sample_position(line, source.height, shown_height);
            const std::int64_t texel_x = across >> 8;
            const std::int64_t texel_y = down >> 8;
            const std::uint64_t after = static_cast<std::uint64_t>(across & 255);
            const std::uint64_t below = static_cast<std::uint64_t>(down & 255);
            const std::array<std::uint64_t, 4> a = texel_colour(source, texel_x, texel_y);
            const std::array<std::uint64_t, 4> b = texel_colour(source, texel_x + 1, texel_y);
            const std::array<std::uint64_t, 4> c = texel_colour(source, texel_x, texel_y + 1);
            const std::array<std::uint64_t, 4> d = texel_colour(source, texel_x + 1, texel_y + 1);
            std::array<std::uint64_t, 4> colour{};
            for (std::size_t index = 0U; index < 4U; ++index) {
                const std::uint64_t upper = a[index] * (256U - after) + b[index] * after;
                const std::uint64_t lower = c[index] * (256U - after) + d[index] * after;
                colour[index] = (upper * (256U - below) + lower * below + 32768U) >> 16U;
            }
            if (row.blend != blit::Blend::copy && colour[3] == 0U) continue;
            blend_part_pixel(pixel_at(surface, x, y), colour, row.opacity * clipped, opaque, row.blend);
        }
    }
}

// The store as Blend::copy at full opacity of a source filled with the
// pixel, over the rectangle's covered area.
void store(std::vector<std::uint8_t>& surface, const bool opaque, const Clip& clip, const FixedRect& rect,
           const std::uint32_t pixel) {
    const std::uint32_t word = opaque ? (pixel | 0xff000000U) : pixel;
    const std::array<std::uint64_t, 4> colour{channel(word, 16U), channel(word, 8U), channel(word, 0U),
                                              channel(word, 24U)};
    for (std::int64_t y = 0; y < static_cast<std::int64_t>(surface_height); ++y) {
        for (std::int64_t x = 0; x < static_cast<std::int64_t>(surface_width); ++x) {
            const std::int64_t area = area_coverage(rect, x, y);
            if (area == 0) continue;
            const std::int64_t clipped = clip_coverage(clip, x, y);
            const std::int64_t weight = (area * clipped + half_unit) / unit;
            if (weight == 0) continue;
            blend_part_pixel(pixel_at(surface, x, y), colour, 255U * static_cast<std::uint64_t>(weight), opaque,
                             blit::Blend::copy);
        }
    }
}

// The clip mask rasterizer (rasterize_clip_mask) as the compositor has it,
// with a workspace that grows.
struct Edge {
    std::int64_t top_x{};
    std::int64_t top_y{};
    std::int64_t bottom_x{};
    std::int64_t bottom_y{};
    std::int32_t winding{};
};
struct Crossing {
    std::int64_t x{};
    std::int32_t winding{};
};

bool edge_above(const Edge& first, const Edge& second) {
    return first.top_y < second.top_y;
}

bool crossing_before(const Crossing& first, const Crossing& second) {
    if (first.x != second.x) return first.x < second.x;
    return first.winding < second.winding;
}

std::int64_t floor_quotient(const std::int64_t numerator, const std::int64_t denominator) {
    std::int64_t quotient = numerator / denominator;
    if (numerator % denominator != 0 && numerator < 0) --quotient;
    return quotient;
}

void append_edge(std::vector<Edge>& edges, const blit::PolygonPoint from, const blit::PolygonPoint to) {
    const std::int64_t from_x = std::llround(from.x * 256.0);
    const std::int64_t from_y = std::llround(from.y * 256.0);
    const std::int64_t to_x = std::llround(to.x * 256.0);
    const std::int64_t to_y = std::llround(to.y * 256.0);
    if (from_y == to_y) return;
    if (from_y < to_y) {
        edges.push_back(Edge{from_x, from_y, to_x, to_y, 1});
    } else {
        edges.push_back(Edge{to_x, to_y, from_x, from_y, -1});
    }
}

void polygon(const std::vector<blit::PolygonPoint>& points, const std::vector<std::size_t>& ends,
             const blit::FillRule rule, const blit::CoverageBounds bounds, std::vector<std::uint16_t>& coverage) {
    const std::size_t width = bounds.width;
    std::vector<Edge> edges;
    std::size_t start = 0U;
    for (const std::size_t end : ends) {
        if (end > start) {
            for (std::size_t index = start; index + 1U < end; ++index) append_edge(edges, points[index], points[index + 1U]);
            append_edge(edges, points[end - 1U], points[start]);
        }
        start = end;
    }
    std::sort(edges.begin(), edges.end(), &edge_above);
    std::vector<std::size_t> active;
    std::vector<Crossing> crossings;
    std::vector<std::int32_t> partial(width + 1U, 0);
    std::vector<std::int32_t> whole_changes(width + 1U, 0);
    const std::int32_t inside_bits = rule == blit::FillRule::even_odd ? 1 : -1;
    const std::int64_t mask_left = bounds.left * unit;
    const std::int64_t mask_right = mask_left + static_cast<std::int64_t>(width) * unit;
    std::size_t next_edge = 0U;
    for (std::uint32_t row = 0U; row < bounds.height; ++row) {
        const std::int64_t row_top = (bounds.top + static_cast<std::int64_t>(row)) * unit;
        while (next_edge < edges.size() && edges[next_edge].top_y < row_top + unit) {
            active.push_back(next_edge);
            ++next_edge;
        }
        std::vector<std::size_t> kept;
        for (const std::size_t index : active) {
            if (edges[index].bottom_y > row_top) kept.push_back(index);
        }
        active = kept;
        for (std::int64_t band = 0; band < blit::polygon_sub_rows; ++band) {
            const std::int64_t sample_y = row_top + (unit * (2 * band + 1)) / (2 * blit::polygon_sub_rows);
            crossings.clear();
            for (const std::size_t index : active) {
                const Edge& edge = edges[index];
                if (sample_y < edge.top_y || sample_y >= edge.bottom_y) continue;
                const std::int64_t x = edge.top_x + floor_quotient((edge.bottom_x - edge.top_x) * (sample_y - edge.top_y),
                                                                   edge.bottom_y - edge.top_y);
                crossings.push_back(Crossing{x, edge.winding});
            }
            std::sort(crossings.begin(), crossings.end(), &crossing_before);
            std::int32_t winding = 0;
            std::int64_t span_start = 0;
            for (const Crossing& crossing : crossings) {
                const bool was_inside = (winding & inside_bits) != 0;
                winding += crossing.winding;
                const bool is_inside = (winding & inside_bits) != 0;
                if (!was_inside && is_inside) span_start = crossing.x;
                if (!was_inside || is_inside) continue;
                const std::int64_t from = std::clamp(span_start, mask_left, mask_right) - mask_left;
                const std::int64_t to = std::clamp(crossing.x, mask_left, mask_right) - mask_left;
                if (to <= from) continue;
                const std::size_t first = static_cast<std::size_t>(from / unit);
                const std::size_t last = static_cast<std::size_t>(to / unit);
                if (first == last) {
                    partial[first] += static_cast<std::int32_t>(to - from);
                    continue;
                }
                partial[first] += static_cast<std::int32_t>(unit - (from - static_cast<std::int64_t>(first) * unit));
                whole_changes[first + 1U] += 1;
                whole_changes[last] -= 1;
                partial[last] += static_cast<std::int32_t>(to - static_cast<std::int64_t>(last) * unit);
            }
        }
        std::int32_t whole = 0;
        for (std::size_t column = 0U; column < width; ++column) {
            whole += whole_changes[column];
            const std::int64_t sum = static_cast<std::int64_t>(partial[column]) + static_cast<std::int64_t>(whole) * unit;
            coverage[static_cast<std::size_t>(row) * width + column] =
                static_cast<std::uint16_t>((sum + blit::polygon_sub_rows / 2) / blit::polygon_sub_rows);
        }
        std::fill(partial.begin(), partial.end(), 0);
        std::fill(whole_changes.begin(), whole_changes.end(), 0);
    }
}

}  // namespace reference

// ---------------------------------------------------------------------------
// Cases.

struct Scene {
    std::vector<std::uint8_t> reference = std::vector<std::uint8_t>(surface_bytes);
    std::vector<std::uint8_t> candidate = std::vector<std::uint8_t>(surface_bytes);
    // A shaped clip's coverage, kept for the case.
    std::vector<std::uint16_t> mask = std::vector<std::uint16_t>(64U * 64U);
    // Sources and coverage of up to three rows.
    std::array<std::vector<std::uint8_t>, 3> sources{};
};

float uniform(corpus::Sequence& sequence, const float low, const float high) {
    const float fraction = static_cast<float>(sequence.next() >> 8U) / 16777216.0F;
    return low + (high - low) * fraction;
}

void fill_background(Scene& scene, corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index + 3U < surface_bytes; index += 4U) {
        const std::uint32_t random = sequence.next();
        const std::uint8_t alpha = static_cast<std::uint8_t>(random >> 24U);
        const std::uint32_t limit = static_cast<std::uint32_t>(alpha) + 1U;
        scene.reference[index + 0U] = static_cast<std::uint8_t>((random & 0xFFU) % limit);
        scene.reference[index + 1U] = static_cast<std::uint8_t>(((random >> 8U) & 0xFFU) % limit);
        scene.reference[index + 2U] = static_cast<std::uint8_t>(((random >> 16U) & 0xFFU) % limit);
        scene.reference[index + 3U] = alpha;
    }
    scene.candidate = scene.reference;
}

blit::BlitTarget candidate_target(Scene& scene, const bool opaque) {
    blit::BlitTarget target{};
    target.pixels = scene.candidate.data();
    target.row_bytes = surface_row_bytes;
    target.width = surface_width;
    target.height = surface_height;
    target.opaque = opaque;
    return target;
}

enum class ClipKind : std::uint8_t { pixels, fractional, rounded, nested, masked };
constexpr std::array<ClipKind, 5> clip_kinds{ClipKind::pixels, ClipKind::fractional, ClipKind::rounded,
                                             ClipKind::nested, ClipKind::masked};

// A shape of `kind`, its mask (for masked) written into the scene.
blit::ClipShape random_shape(Scene& scene, corpus::Sequence& sequence, const ClipKind kind) {
    blit::ClipShape shape{};
    const double left = std::floor(uniform(sequence, -4.0F, 30.0F));
    const double top = std::floor(uniform(sequence, -4.0F, 24.0F));
    shape.rect = blit::ClipArea{left, top, std::floor(uniform(sequence, 4.0F, 60.0F)),
                                std::floor(uniform(sequence, 4.0F, 50.0F))};
    if (kind == ClipKind::pixels) return shape;
    // Edges at 1/64 of a pixel, so the fixed-point rounding is exact.
    const double phase = static_cast<double>(sequence.pick(64U)) / 64.0;
    shape.rect.x += phase;
    shape.rect.width += static_cast<double>(sequence.pick(64U)) / 64.0;
    if (kind == ClipKind::rounded || kind == ClipKind::nested) {
        blit::RoundedClipArea rounded{};
        rounded.area = blit::ClipArea{uniform(sequence, -2.0F, 20.0F), uniform(sequence, -2.0F, 16.0F),
                                      uniform(sequence, 8.0F, 64.0F), uniform(sequence, 8.0F, 50.0F)};
        rounded.radius = uniform(sequence, 0.0F, 14.0F);
        shape.rounded = rounded;
        if (kind == ClipKind::nested) {
            blit::RoundedClipArea outer{};
            outer.area = blit::ClipArea{rounded.area.x - 3.0, rounded.area.y - 2.0, rounded.area.width + 4.0,
                                        rounded.area.height + 3.0};
            outer.radius = uniform(sequence, 0.0F, 20.0F);
            shape.outer_rounded = outer;
        }
    }
    if (kind == ClipKind::masked) {
        blit::CoverageClipView mask{};
        mask.width = 40U + static_cast<std::uint32_t>(sequence.pick(24U));
        mask.height = 30U + static_cast<std::uint32_t>(sequence.pick(30U));
        mask.left = static_cast<std::int64_t>(sequence.pick(20U)) - 4;
        mask.top = static_cast<std::int64_t>(sequence.pick(16U)) - 4;
        const std::size_t entries = static_cast<std::size_t>(mask.width) * mask.height;
        for (std::size_t index = 0U; index < entries; ++index) {
            const std::uint32_t pick = sequence.next() % 20U;
            std::uint16_t value = 256U;
            if (pick < 3U) value = 0U;
            if (pick >= 3U && pick < 6U) value = static_cast<std::uint16_t>(sequence.next() % 300U);
            scene.mask[index] = value;
        }
        mask.coverage = std::span<const std::uint16_t>(scene.mask.data(), entries);
        shape.mask = mask;
    }
    return shape;
}

blit::StraightColour random_colour(corpus::Sequence& sequence) {
    const std::uint32_t random = sequence.next();
    blit::StraightColour colour{};
    colour.red = static_cast<std::uint8_t>(random);
    colour.green = static_cast<std::uint8_t>(random >> 8U);
    colour.blue = static_cast<std::uint8_t>(random >> 16U);
    const std::uint32_t pick = sequence.next() % 4U;
    colour.alpha = pick == 0U ? std::uint8_t{255U} : static_cast<std::uint8_t>(sequence.next());
    return colour;
}

// Premultiplied pixels; `solid` gives every alpha 255, else a mix of clear,
// opaque and translucent pixels.
blit::PixelSource random_source(std::vector<std::uint8_t>& storage, corpus::Sequence& sequence, const std::uint32_t width,
                                const std::uint32_t height, const bool solid) {
    const std::size_t row_bytes = static_cast<std::size_t>(width) * 4U + 4U * sequence.pick(3U);
    storage.assign(row_bytes * height, 0U);
    for (std::uint32_t y = 0U; y < height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            const std::uint32_t random = sequence.next();
            std::uint32_t alpha = random >> 24U;
            const std::uint32_t pick = sequence.next() % 4U;
            if (pick == 0U) alpha = 0U;
            if (pick == 1U || solid) alpha = 255U;
            const std::uint32_t limit = alpha + 1U;
            std::uint8_t* const pixel = storage.data() + static_cast<std::size_t>(y) * row_bytes + x * 4U;
            pixel[0] = static_cast<std::uint8_t>((random & 0xFFU) % limit);
            pixel[1] = static_cast<std::uint8_t>(((random >> 8U) & 0xFFU) % limit);
            pixel[2] = static_cast<std::uint8_t>(((random >> 16U) & 0xFFU) % limit);
            pixel[3] = static_cast<std::uint8_t>(alpha);
        }
    }
    blit::PixelSource source{};
    source.pixels = std::span<const std::uint8_t>(storage.data(), storage.size());
    source.width = width;
    source.height = height;
    source.row_bytes = row_bytes;
    return source;
}

blit::CoverageSource random_coverage(std::vector<std::uint8_t>& storage, corpus::Sequence& sequence,
                                     const std::uint32_t width, const std::uint32_t height) {
    const std::size_t row_bytes = width + sequence.pick(4U);
    storage.assign(row_bytes * height, 0U);
    // Byte by byte, or in runs (clear, wholly covered or mixed, up to 80
    // long), which the blitter sorts by blocks of 64 and groups of 16.
    const bool runs = sequence.pick(2U) == 0U;
    std::size_t run_left = 0U;
    std::uint32_t run_kind = 0U;
    for (std::size_t index = 0U; index < storage.size(); ++index) {
        std::uint32_t pick = sequence.next() % 4U;
        if (runs) {
            if (run_left == 0U) {
                run_left = 1U + sequence.pick(80U);
                run_kind = sequence.next() % 3U;
            }
            --run_left;
            pick = run_kind == 2U ? pick : run_kind;
        }
        std::uint8_t value = static_cast<std::uint8_t>(sequence.next());
        if (pick == 0U) value = 0U;
        if (pick == 1U) value = 255U;
        storage[index] = value;
    }
    blit::CoverageSource source{};
    source.pixels = std::span<const std::uint8_t>(storage.data(), storage.size());
    source.width = width;
    source.height = height;
    source.row_bytes = row_bytes;
    source.left = static_cast<std::int64_t>(sequence.pick(60U)) - 8;
    source.top = static_cast<std::int64_t>(sequence.pick(44U)) - 8;
    return source;
}

bool same(const Scene& scene, const char* blitter, const std::size_t index, const ClipKind kind, const bool opaque) {
    for (std::size_t offset = 0U; offset < surface_bytes; ++offset) {
        if (scene.reference[offset] == scene.candidate[offset]) continue;
        const std::size_t y = offset / surface_row_bytes;
        const std::size_t x = (offset % surface_row_bytes) / 4U;
        std::printf("%s case %zu clip %d opaque %d: byte %zu (pixel %zu, %zu) reference %u candidate %u\n", blitter,
                    index, static_cast<int>(kind), opaque ? 1 : 0, offset, x, y,
                    static_cast<unsigned>(scene.reference[offset]), static_cast<unsigned>(scene.candidate[offset]));
        return false;
    }
    return true;
}

// The case's clip for both sides.
struct CaseClip {
    ClipKind kind{};
    blit::BlitClip clip{};
    reference::Clip reference{};
};

std::optional<CaseClip> random_clip(Scene& scene, corpus::Sequence& sequence, const std::size_t index) {
    CaseClip result{};
    result.kind = clip_kinds[index % clip_kinds.size()];
    const blit::ClipShape shape = random_shape(scene, sequence, result.kind);
    const std::optional<blit::BlitClip> clip = blit::clip_of_shape(shape);
    if (!clip.has_value()) return std::nullopt;
    result.clip = *clip;
    result.reference = reference::prepare_clip(shape);
    return result;
}

constexpr std::array<blit::Blend, 14> blends{
    blit::Blend::source_over, blit::Blend::plus,       blit::Blend::multiply,  blit::Blend::screen,
    blit::Blend::copy,        blit::Blend::overlay,    blit::Blend::darken,    blit::Blend::lighten,
    blit::Blend::color_dodge, blit::Blend::color_burn, blit::Blend::hard_light, blit::Blend::soft_light,
    blit::Blend::difference,  blit::Blend::exclusion};

bool check_clip_coverage(Scene& scene, corpus::Sequence& sequence) {
    std::vector<std::uint16_t> written(80U * 64U);
    for (std::size_t index = 0U; index < cases_per_blitter; ++index) {
        const std::optional<CaseClip> clip = random_clip(scene, sequence, index);
        if (!clip.has_value()) {
            std::printf("clip_of_shape refused a valid shape, case %zu\n", index);
            return false;
        }
        const blit::CoverageBounds bounds{-4, -4, 80U, 64U};
        if (!blit::write_clip_coverage((*clip).clip, bounds, written)) {
            std::printf("write_clip_coverage refused, case %zu\n", index);
            return false;
        }
        for (std::int64_t y = bounds.top; y < bounds.top + 64; ++y) {
            for (std::int64_t x = bounds.left; x < bounds.left + 80; ++x) {
                const std::uint32_t expected = static_cast<std::uint32_t>(reference::clip_coverage((*clip).reference, x, y));
                const std::uint32_t single = blit::clip_coverage((*clip).clip, x, y);
                const std::uint32_t kept =
                    written[static_cast<std::size_t>(y - bounds.top) * 80U + static_cast<std::size_t>(x - bounds.left)];
                if (single != expected || kept != expected) {
                    std::printf("clip coverage case %zu pixel (%lld, %lld): reference %u single %u written %u\n", index,
                                static_cast<long long>(x), static_cast<long long>(y), expected, single, kept);
                    return false;
                }
            }
        }
    }
    // Invalid shapes are refused.
    blit::ClipShape bad{};
    bad.rect = blit::ClipArea{std::nan(""), 0.0, 4.0, 4.0};
    if (blit::clip_of_shape(bad).has_value()) {
        std::puts("clip_of_shape accepted a NaN edge");
        return false;
    }
    bad.rect = blit::ClipArea{0.0, 0.0, 4.0, 4.0};
    bad.rounded = blit::RoundedClipArea{blit::ClipArea{0.0, 0.0, 4.0, 4.0}, -1.0};
    if (blit::clip_of_shape(bad).has_value()) {
        std::puts("clip_of_shape accepted a negative radius");
        return false;
    }
    return true;
}

bool check_store(Scene& scene, corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_blitter; ++index) {
        fill_background(scene, sequence);
        const std::optional<CaseClip> clip = random_clip(scene, sequence, index);
        if (!clip.has_value()) return false;
        const bool opaque = sequence.pick(4U) == 0U;
        const bool scaled = sequence.pick(2U) == 0U;
        const std::size_t count = 1U + sequence.pick(3U);
        std::array<blit::StoreRow, 3> rows{};
        std::array<blit::ScaledStoreRow, 3> scaled_rows{};
        for (std::size_t row = 0U; row < count; ++row) {
            const std::uint32_t pixel = blit::premultiplied_word(random_colour(sequence));
            const std::int64_t left = static_cast<std::int64_t>(sequence.pick(70U)) - 6;
            const std::int64_t top = static_cast<std::int64_t>(sequence.pick(50U)) - 6;
            rows[row] = blit::StoreRow{blit::PixelRect{left, top, left + static_cast<std::int64_t>(sequence.pick(50U)),
                                                       top + static_cast<std::int64_t>(sequence.pick(40U))},
                                       pixel};
            blit::FixedRect fixed{left * 256 + static_cast<std::int64_t>(sequence.pick(256U)),
                                  top * 256 + static_cast<std::int64_t>(sequence.pick(256U)), 0, 0};
            fixed.right = fixed.left + static_cast<std::int64_t>(sequence.pick(40U * 256U));
            fixed.bottom = fixed.top + static_cast<std::int64_t>(sequence.pick(30U * 256U));
            scaled_rows[row] = blit::ScaledStoreRow{fixed, pixel};
        }
        const blit::BlitTarget target = candidate_target(scene, opaque);
        blit::BlitStatus status = blit::BlitStatus::success;
        for (std::size_t row = 0U; row < count; ++row) {
            if (scaled) {
                const blit::FixedRect& fixed = scaled_rows[row].rect;
                const reference::FixedRect rect{fixed.left, fixed.top, fixed.right, fixed.bottom};
                reference::store(scene.reference, opaque, (*clip).reference, rect, scaled_rows[row].pixel);
            } else {
                const blit::PixelRect& pixels = rows[row].rect;
                const reference::FixedRect rect{pixels.left * 256, pixels.top * 256, pixels.right * 256,
                                                pixels.bottom * 256};
                if (pixels.left < pixels.right && pixels.top < pixels.bottom) {
                    reference::store(scene.reference, opaque, (*clip).reference, rect, rows[row].pixel);
                }
            }
        }
        if (scaled) {
            status = blit::store_scaled(target, (*clip).clip, std::span<const blit::ScaledStoreRow>(scaled_rows.data(), count));
        } else {
            status = blit::store(target, (*clip).clip, std::span<const blit::StoreRow>(rows.data(), count));
        }
        if (status != blit::BlitStatus::success) {
            std::printf("store refused case %zu\n", index);
            return false;
        }
        if (!same(scene, scaled ? "store_scaled" : "store", index, (*clip).kind, opaque)) return false;
        // store_affine with an axis-aligned map of scale 1 or 2 is the
        // scaled store of the mapped rectangle.
        if (!scaled) continue;
        fill_background(scene, sequence);
        const double scale = sequence.pick(2U) == 0U ? 1.0 : 2.0;
        const double shift_x = static_cast<double>(sequence.pick(8U)) + static_cast<double>(sequence.pick(4U)) / 4.0;
        const double shift_y = static_cast<double>(sequence.pick(8U)) + static_cast<double>(sequence.pick(4U)) / 4.0;
        const blit::FixedRect& fixed = scaled_rows[0].rect;
        blit::AffineStoreRow affine{};
        affine.rect = blit::ClipArea{static_cast<double>(fixed.left) / 256.0 / scale - shift_x / scale,
                                     static_cast<double>(fixed.top) / 256.0 / scale - shift_y / scale,
                                     static_cast<double>(fixed.right - fixed.left) / 256.0 / scale,
                                     static_cast<double>(fixed.bottom - fixed.top) / 256.0 / scale};
        affine.map = blit::AffineMap{scale, 0.0, shift_x, 0.0, scale, shift_y};
        affine.pixel = scaled_rows[0].pixel;
        if (fixed.right <= fixed.left || fixed.bottom <= fixed.top) continue;
        const reference::FixedRect rect{fixed.left, fixed.top, fixed.right, fixed.bottom};
        reference::store(scene.reference, opaque, (*clip).reference, rect, affine.pixel);
        if (blit::store_affine(target, (*clip).clip, std::span<const blit::AffineStoreRow>(&affine, 1U)) !=
            blit::BlitStatus::success) {
            std::printf("store_affine refused case %zu\n", index);
            return false;
        }
        if (!same(scene, "store_affine", index, (*clip).kind, opaque)) return false;
    }
    return true;
}

bool check_copy_and_pixels(Scene& scene, corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_blitter; ++index) {
        fill_background(scene, sequence);
        const std::optional<CaseClip> clip = random_clip(scene, sequence, index);
        if (!clip.has_value()) return false;
        const bool opaque = sequence.pick(4U) == 0U;
        const bool copy = sequence.pick(3U) == 0U;
        const std::size_t count = 1U + sequence.pick(3U);
        std::array<blit::PixelsRow, 3> rows{};
        std::array<blit::CopyRow, 3> copies{};
        for (std::size_t row = 0U; row < count; ++row) {
            const std::uint32_t width = 1U + static_cast<std::uint32_t>(sequence.pick(150U));
            const std::uint32_t height = 1U + static_cast<std::uint32_t>(sequence.pick(48U));
            const bool solid = copy || sequence.pick(3U) == 0U;
            blit::PixelsRow& made = rows[row];
            made.source = random_source(scene.sources[row], sequence, width, height, solid);
            made.left = static_cast<std::int64_t>(sequence.pick(70U)) - 10;
            made.top = static_cast<std::int64_t>(sequence.pick(50U)) - 10;
            made.opacity = copy || sequence.pick(2U) == 0U ? std::uint8_t{255U} : static_cast<std::uint8_t>(sequence.next());
            made.blend = copy ? blit::Blend::source_over : blends[sequence.pick(blends.size())];
            made.solid = solid;
            if (!solid && sequence.pick(2U) == 0U) {
                // A proved solid interior: those pixels made opaque.
                const std::int64_t left = static_cast<std::int64_t>(sequence.pick(width));
                const std::int64_t top = static_cast<std::int64_t>(sequence.pick(height));
                made.solid_interior = blit::PixelRect{left, top, left + static_cast<std::int64_t>(sequence.pick(width - static_cast<std::uint32_t>(left) + 1U)),
                                                      top + static_cast<std::int64_t>(sequence.pick(height - static_cast<std::uint32_t>(top) + 1U))};
                for (std::int64_t y = made.solid_interior.top; y < made.solid_interior.bottom; ++y) {
                    for (std::int64_t x = made.solid_interior.left; x < made.solid_interior.right; ++x) {
                        scene.sources[row][static_cast<std::size_t>(y) * made.source.row_bytes + static_cast<std::size_t>(x) * 4U + 3U] = 255U;
                    }
                }
            }
            copies[row] = blit::CopyRow{made.source, made.left, made.top};
        }
        const blit::BlitTarget target = candidate_target(scene, opaque);
        for (std::size_t row = 0U; row < count; ++row) reference::pixels(scene.reference, opaque, (*clip).reference, rows[row]);
        blit::BlitStatus status = blit::BlitStatus::success;
        if (copy) {
            status = blit::copy_rows(target, (*clip).clip, std::span<const blit::CopyRow>(copies.data(), count));
        } else {
            status = blit::blend_pixels(target, (*clip).clip, std::span<const blit::PixelsRow>(rows.data(), count));
        }
        if (status != blit::BlitStatus::success) {
            std::printf("pixels refused case %zu\n", index);
            return false;
        }
        if (!same(scene, copy ? "copy_rows" : "blend_pixels", index, (*clip).kind, opaque)) return false;
    }
    return true;
}

// Random clips are narrower than a block. Exercise the full 64-pixel
// interior with no solid hint, including a last lane that changes the
// classification. Keep this sequence independent of the random corpus.
bool check_over_blocks(Scene& scene) {
    corpus::Sequence sequence{};
    constexpr std::array<std::uint32_t, 4> widths{63U, 64U, 65U, 71U};
    constexpr std::array<std::uint8_t, 2> opacities{255U, 173U};
    const blit::PixelRect bounds{0, 0, surface_width, 4};
    const blit::BlitClip clip = blit::clip_of_pixels(bounds);
    reference::Clip expected{};
    expected.rect = reference::FixedRect{0, 0, surface_width * 256, 4 * 256};
    for (const std::uint32_t width : widths) {
        std::vector<std::uint8_t>& bytes = scene.sources[0];
        const blit::PixelSource source = random_source(bytes, sequence, width, 4U, false);
        const std::size_t stride = source.row_bytes;
        // Clear, solid, clear except one white pixel, then random.
        std::fill_n(bytes.data(), stride, std::uint8_t{0});
        std::fill_n(bytes.data() + stride, stride, std::uint8_t{255});
        std::fill_n(bytes.data() + stride * 2U, stride, std::uint8_t{0});
        const std::size_t last = std::min(width, 64U) - 1U;
        std::fill_n(bytes.data() + stride * 2U + last * 4U, 4U, std::uint8_t{255});
        for (const std::uint8_t opacity : opacities) {
            const std::array<blit::PixelsRow, 1> rows{blit::PixelsRow{source, 1, 0, opacity}};
            for (const bool opaque : {false, true}) {
                fill_background(scene, sequence);
                const blit::BlitTarget target = candidate_target(scene, opaque);
                reference::pixels(scene.reference, opaque, expected, rows[0]);
                const blit::BlitStatus status = blit::blend_pixels(target, clip, rows);
                if (status != blit::BlitStatus::success) return false;
                if (!same(scene, "over block", width, ClipKind::pixels, opaque)) return false;
            }
        }
    }
    return true;
}

// The same horizontal sample can serve several rows, the next pair
// can share one row, or both rows can change. Exercise all three with
// a clipped, wide source and a nontrivial upper texel.
bool check_scaled_reuse(Scene& scene) {
    corpus::Sequence sequence{};
    constexpr std::array<std::uint32_t, 5> heights{13U, 37U, 41U, 73U, 157U};
    const blit::PixelRect bounds{1, 1, surface_width - 1, surface_height - 1};
    const blit::BlitClip clip = blit::clip_of_pixels(bounds);
    reference::Clip expected{};
    expected.rect = reference::FixedRect{bounds.left * 256, bounds.top * 256,
                                          bounds.right * 256, bounds.bottom * 256};
    for (const std::uint32_t height : heights) {
        const blit::PixelSource source = random_source(scene.sources[0], sequence, 359U, 37U, false);
        const blit::ScaledPixelsRow row{source, -117, -3, 271U, height, 191U};
        const std::array<blit::ScaledPixelsRow, 1> rows{row};
        for (const bool opaque : {false, true}) {
            fill_background(scene, sequence);
            const blit::BlitTarget target = candidate_target(scene, opaque);
            reference::scaled(scene.reference, opaque, expected, row);
            const blit::BlitStatus status = blit::blend_pixels_scaled(target, clip, rows);
            if (status != blit::BlitStatus::success) return false;
            if (!same(scene, "scaled reuse", height, ClipKind::pixels, opaque)) return false;
        }
    }
    return true;
}

bool check_scaled(Scene& scene, corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_blitter; ++index) {
        fill_background(scene, sequence);
        const std::optional<CaseClip> clip = random_clip(scene, sequence, index);
        if (!clip.has_value()) return false;
        const bool opaque = sequence.pick(4U) == 0U;
        const std::uint32_t width = 1U + static_cast<std::uint32_t>(sequence.pick(40U));
        const std::uint32_t height = 1U + static_cast<std::uint32_t>(sequence.pick(30U));
        const bool solid = sequence.pick(3U) == 0U;
        blit::ScaledPixelsRow row{};
        row.source = random_source(scene.sources[0], sequence, width, height, solid);
        row.left = static_cast<std::int64_t>(sequence.pick(40U)) - 6;
        row.top = static_cast<std::int64_t>(sequence.pick(30U)) - 6;
        row.shown_width = static_cast<std::uint32_t>(sequence.pick(90U));
        row.shown_height = static_cast<std::uint32_t>(sequence.pick(70U));
        row.opacity = sequence.pick(2U) == 0U ? std::uint8_t{255U} : static_cast<std::uint8_t>(sequence.next());
        row.blend = sequence.pick(2U) == 0U ? blit::Blend::source_over : blends[sequence.pick(blends.size())];
        const blit::BlitTarget target = candidate_target(scene, opaque);
        reference::scaled(scene.reference, opaque, (*clip).reference, row);
        if (blit::blend_pixels_scaled(target, (*clip).clip, std::span<const blit::ScaledPixelsRow>(&row, 1U)) !=
            blit::BlitStatus::success) {
            std::printf("blend_pixels_scaled refused case %zu\n", index);
            return false;
        }
        if (!same(scene, "blend_pixels_scaled", index, (*clip).kind, opaque)) return false;
        // The affine form with the scale as a map whose arithmetic is exact
        // (a power-of-two ratio, a whole-pixel translation) samples the same
        // texels with the same weights.
        if (row.shown_width == 0U || row.shown_height == 0U) continue;
        const std::uint32_t factor = 1U << sequence.pick(3U);
        fill_background(scene, sequence);
        blit::ScaledPixelsRow exact = row;
        exact.shown_width = width * factor;
        exact.shown_height = height * factor;
        reference::scaled(scene.reference, opaque, (*clip).reference, exact);
        blit::AffinePixelsRow affine{};
        affine.source = row.source;
        affine.map = blit::AffineMap{static_cast<double>(factor), 0.0, static_cast<double>(row.left), 0.0,
                                     static_cast<double>(factor), static_cast<double>(row.top)};
        affine.opacity = row.opacity;
        affine.blend = row.blend;
        if (blit::blend_pixels_affine(target, (*clip).clip, std::span<const blit::AffinePixelsRow>(&affine, 1U)) !=
            blit::BlitStatus::success) {
            std::printf("blend_pixels_affine refused case %zu\n", index);
            return false;
        }
        if (!same(scene, "blend_pixels_affine", index, (*clip).kind, opaque)) return false;
    }
    return true;
}

bool check_coverage(Scene& scene, corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_blitter; ++index) {
        fill_background(scene, sequence);
        const std::optional<CaseClip> clip = random_clip(scene, sequence, index);
        if (!clip.has_value()) return false;
        const bool opaque = sequence.pick(4U) == 0U;
        const std::size_t count = 1U + sequence.pick(3U);
        std::array<blit::CoverageRow, 3> rows{};
        for (std::size_t row = 0U; row < count; ++row) {
            rows[row].coverage = random_coverage(scene.sources[row], sequence, 1U + static_cast<std::uint32_t>(sequence.pick(150U)),
                                                 1U + static_cast<std::uint32_t>(sequence.pick(50U)));
            rows[row].colour = random_colour(sequence);
            rows[row].mode = sequence.pick(3U) == 0U ? blit::CoverageMode::source : blit::CoverageMode::source_over;
        }
        const blit::BlitTarget target = candidate_target(scene, opaque);
        for (std::size_t row = 0U; row < count; ++row) reference::coverage(scene.reference, opaque, (*clip).reference, rows[row]);
        if (blit::blend_coverage(target, (*clip).clip, std::span<const blit::CoverageRow>(rows.data(), count)) !=
            blit::BlitStatus::success) {
            std::printf("blend_coverage refused case %zu\n", index);
            return false;
        }
        if (!same(scene, "blend_coverage", index, (*clip).kind, opaque)) return false;
        // With the coverage's runs of 255 named as whole runs (some of them,
        // and one out of order), the same bytes.
        fill_background(scene, sequence);
        reference::coverage(scene.reference, opaque, (*clip).reference, rows[0]);
        std::vector<blit::CoverageSpan> runs;
        const blit::CoverageSource& source = rows[0].coverage;
        for (std::uint32_t y = 0U; y < source.height; ++y) {
            std::uint32_t x = 0U;
            while (x < source.width) {
                if (source.pixels[y * source.row_bytes + x] != 255U) {
                    ++x;
                    continue;
                }
                const std::uint32_t start = x;
                while (x < source.width && source.pixels[y * source.row_bytes + x] == 255U) ++x;
                if (sequence.pick(4U) != 0U) {
                    runs.push_back(blit::CoverageSpan{source.top + static_cast<std::int64_t>(y),
                                                      source.left + static_cast<std::int64_t>(start),
                                                      source.left + static_cast<std::int64_t>(x)});
                }
            }
        }
        if (runs.size() > 2U) std::swap(runs[runs.size() - 1U], runs[runs.size() - 2U]);
        blit::CoverageRow spanned = rows[0];
        spanned.full = std::span<const blit::CoverageSpan>(runs.data(), runs.size());
        if (blit::blend_coverage(target, (*clip).clip, std::span<const blit::CoverageRow>(&spanned, 1U)) !=
            blit::BlitStatus::success) {
            return false;
        }
        if (!same(scene, "blend_coverage with whole runs", index, (*clip).kind, opaque)) return false;
        // With row extents (a blend generation's, CoverageRow::extents) the
        // bytes outside each row's written columns, and inside its whole
        // runs, are not read: made stale here, the same bytes.
        {
            fill_background(scene, sequence);
            reference::coverage(scene.reference, opaque, (*clip).reference, rows[0]);
            std::vector<blit::CoverageSpan> ordered;
            std::vector<blit::CoverageRowExtent> extents(source.height);
            std::vector<std::uint8_t> stale(source.pixels.begin(), source.pixels.end());
            for (std::uint32_t y = 0U; y < source.height; ++y) {
                const std::size_t row_at = static_cast<std::size_t>(y) * source.row_bytes;
                std::uint32_t first = source.width;
                std::uint32_t end = 0U;
                for (std::uint32_t x = 0U; x < source.width; ++x) {
                    if (source.pixels[row_at + x] == 0U) continue;
                    first = std::min(first, x);
                    end = x + 1U;
                }
                // Some rows written wider than they reach.
                if (first < end && sequence.pick(3U) == 0U && first > 0U) first -= 1U;
                if (first < end) {
                    extents[y] = blit::CoverageRowExtent{source.left + static_cast<std::int64_t>(first),
                                                         source.left + static_cast<std::int64_t>(end)};
                }
                for (std::uint32_t x = 0U; x < source.width; ++x) {
                    const bool outside = x < first || x >= end;
                    if (outside) stale[row_at + x] = static_cast<std::uint8_t>(1U + sequence.pick(255U));
                }
                std::uint32_t x = first;
                while (x < end) {
                    if (source.pixels[row_at + x] != 255U) {
                        ++x;
                        continue;
                    }
                    const std::uint32_t start = x;
                    while (x < end && source.pixels[row_at + x] == 255U) ++x;
                    if (sequence.pick(4U) == 0U) continue;
                    ordered.push_back(blit::CoverageSpan{source.top + static_cast<std::int64_t>(y),
                                                         source.left + static_cast<std::int64_t>(start),
                                                         source.left + static_cast<std::int64_t>(x)});
                    for (std::uint32_t at = start; at < x; ++at) {
                        stale[row_at + at] = static_cast<std::uint8_t>(sequence.pick(256U));
                    }
                }
            }
            blit::CoverageRow tracked = rows[0];
            tracked.coverage.pixels = std::span<const std::uint8_t>(stale.data(), stale.size());
            tracked.full = std::span<const blit::CoverageSpan>(ordered.data(), ordered.size());
            tracked.extents = std::span<const blit::CoverageRowExtent>(extents.data(), extents.size());
            if (blit::blend_coverage(target, (*clip).clip, std::span<const blit::CoverageRow>(&tracked, 1U)) !=
                blit::BlitStatus::success) {
                return false;
            }
            if (!same(scene, "blend_coverage with row extents", index, (*clip).kind, opaque)) return false;
        }
        // At its own size the scaled form samples each byte whole, and the
        // identity affine form likewise: both are blend_coverage.
        fill_background(scene, sequence);
        reference::coverage(scene.reference, opaque, (*clip).reference, rows[0]);
        blit::ScaledCoverageRow scaled{};
        scaled.coverage = rows[0].coverage;
        scaled.colour = rows[0].colour;
        scaled.mode = rows[0].mode;
        if (blit::blend_coverage_scaled(target, (*clip).clip, std::span<const blit::ScaledCoverageRow>(&scaled, 1U)) !=
            blit::BlitStatus::success) {
            return false;
        }
        if (!same(scene, "blend_coverage_scaled", index, (*clip).kind, opaque)) return false;
        fill_background(scene, sequence);
        reference::coverage(scene.reference, opaque, (*clip).reference, rows[0]);
        blit::AffineCoverageRow affine{};
        affine.coverage = rows[0].coverage;
        affine.map = blit::AffineMap{1.0, 0.0, static_cast<double>(rows[0].coverage.left), 0.0, 1.0,
                                     static_cast<double>(rows[0].coverage.top)};
        affine.colour = rows[0].colour;
        affine.mode = rows[0].mode;
        if (blit::blend_coverage_affine(target, (*clip).clip, std::span<const blit::AffineCoverageRow>(&affine, 1U)) !=
            blit::BlitStatus::success) {
            return false;
        }
        if (!same(scene, "blend_coverage_affine", index, (*clip).kind, opaque)) return false;
    }
    return true;
}

// blend_colour is blend_coverage at a coverage of 255 over its rectangle:
// the reference blends that coverage, the candidate the colour alone.
bool check_colour(Scene& scene, corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_blitter; ++index) {
        fill_background(scene, sequence);
        const std::optional<CaseClip> clip = random_clip(scene, sequence, index);
        if (!clip.has_value()) return false;
        const bool opaque = sequence.pick(4U) == 0U;
        const std::size_t count = 1U + sequence.pick(3U);
        std::array<blit::ColourRow, 3> rows{};
        for (std::size_t row = 0U; row < count; ++row) {
            const std::uint32_t width = 1U + static_cast<std::uint32_t>(sequence.pick(150U));
            const std::uint32_t height = 1U + static_cast<std::uint32_t>(sequence.pick(50U));
            const std::int64_t left = static_cast<std::int64_t>(sequence.pick(60U)) - 8;
            const std::int64_t top = static_cast<std::int64_t>(sequence.pick(44U)) - 8;
            rows[row].rect = blit::PixelRect{left, top, left + static_cast<std::int64_t>(width),
                                             top + static_cast<std::int64_t>(height)};
            rows[row].colour = random_colour(sequence);
            // An opaque colour a quarter of the time: the interior is stored.
            if (sequence.pick(4U) == 0U) rows[row].colour.alpha = 255U;
            std::vector<std::uint8_t>& storage = scene.sources[row];
            storage.assign(static_cast<std::size_t>(width) * height, 255U);
            blit::CoverageRow covered{};
            covered.coverage.pixels = std::span<const std::uint8_t>(storage.data(), storage.size());
            covered.coverage.width = width;
            covered.coverage.height = height;
            covered.coverage.row_bytes = width;
            covered.coverage.left = left;
            covered.coverage.top = top;
            covered.colour = rows[row].colour;
            reference::coverage(scene.reference, opaque, (*clip).reference, covered);
        }
        const blit::BlitTarget target = candidate_target(scene, opaque);
        if (blit::blend_colour(target, (*clip).clip, std::span<const blit::ColourRow>(rows.data(), count)) !=
            blit::BlitStatus::success) {
            std::printf("blend_colour refused case %zu\n", index);
            return false;
        }
        if (!same(scene, "blend_colour", index, (*clip).kind, opaque)) return false;
    }
    return true;
}

bool check_polygon(corpus::Sequence& sequence) {
    blit::PolygonWorkspace workspace;
    workspace.reserve(64U, 96U);
    std::vector<std::uint16_t> expected(96U * 80U);
    std::vector<std::uint16_t> candidate(96U * 80U);
    for (std::size_t index = 0U; index < cases_per_blitter; ++index) {
        std::vector<blit::PolygonPoint> points;
        std::vector<std::size_t> ends;
        const std::size_t contours = 1U + sequence.pick(3U);
        for (std::size_t contour = 0U; contour < contours; ++contour) {
            const std::size_t vertices = 3U + sequence.pick(10U);
            for (std::size_t vertex = 0U; vertex < vertices; ++vertex) {
                points.push_back(blit::PolygonPoint{uniform(sequence, -10.0F, 100.0F), uniform(sequence, -10.0F, 90.0F)});
            }
            ends.push_back(points.size());
        }
        const blit::FillRule rule = sequence.pick(2U) == 0U ? blit::FillRule::nonzero : blit::FillRule::even_odd;
        const blit::CoverageBounds bounds{static_cast<std::int64_t>(sequence.pick(10U)) - 5,
                                          static_cast<std::int64_t>(sequence.pick(10U)) - 5,
                                          1U + static_cast<std::uint32_t>(sequence.pick(96U)),
                                          1U + static_cast<std::uint32_t>(sequence.pick(80U))};
        std::fill(expected.begin(), expected.end(), std::uint16_t{0U});
        std::fill(candidate.begin(), candidate.end(), std::uint16_t{0U});
        reference::polygon(points, ends, rule, bounds, expected);
        const blit::PolygonStatus status = blit::polygon_coverage(points, ends, rule, bounds, workspace, candidate);
        if (status != blit::PolygonStatus::success || expected != candidate) {
            std::printf("polygon_coverage case %zu differs (status %d)\n", index, static_cast<int>(status));
            return false;
        }
        // Nested clips: the product with an enclosing mask, as
        // intersect_clip_mask forms it.
        std::vector<std::uint16_t> enclosing(40U * 40U);
        for (std::uint16_t& value : enclosing) value = static_cast<std::uint16_t>(sequence.next() % 260U);
        const blit::CoverageBounds enclosing_bounds{static_cast<std::int64_t>(sequence.pick(30U)),
                                                    static_cast<std::int64_t>(sequence.pick(30U)), 40U, 40U};
        std::vector<std::uint16_t> product = candidate;
        if (!blit::intersect_coverage(enclosing_bounds, enclosing, bounds, product)) return false;
        for (std::uint32_t y = 0U; y < bounds.height; ++y) {
            for (std::uint32_t x = 0U; x < bounds.width; ++x) {
                const std::int64_t ex = bounds.left + x - enclosing_bounds.left;
                const std::int64_t ey = bounds.top + y - enclosing_bounds.top;
                std::uint32_t outer = 0U;
                if (ex >= 0 && ey >= 0 && ex < 40 && ey < 40) {
                    outer = std::min<std::uint32_t>(enclosing[static_cast<std::size_t>(ey) * 40U + static_cast<std::size_t>(ex)], 256U);
                }
                const std::uint32_t inner = std::min<std::uint32_t>(candidate[y * bounds.width + x], 256U);
                const std::uint32_t wanted = (inner * outer + 128U) / 256U;
                if (product[y * bounds.width + x] != wanted) {
                    std::printf("intersect_coverage case %zu pixel (%u, %u): %u, wanted %u\n", index, x, y,
                                static_cast<unsigned>(product[y * bounds.width + x]), wanted);
                    return false;
                }
            }
        }
    }
    // A polygon beyond the reserved workspace is refused and writes nothing.
    std::vector<blit::PolygonPoint> many(65U, blit::PolygonPoint{1.0, 1.0});
    std::vector<std::size_t> one_end{many.size()};
    std::fill(candidate.begin(), candidate.end(), std::uint16_t{7U});
    const blit::PolygonStatus refused =
        blit::polygon_coverage(many, one_end, blit::FillRule::nonzero, blit::CoverageBounds{0, 0, 8U, 8U}, workspace, candidate);
    if (refused != blit::PolygonStatus::workspace_too_small || candidate[0] != 7U) {
        std::puts("polygon_coverage did not refuse a polygon beyond its workspace");
        return false;
    }
    return true;
}

// A blit with an invalid argument writes nothing.
bool check_refusals(Scene& scene, corpus::Sequence& sequence) {
    fill_background(scene, sequence);
    const blit::BlitTarget target = candidate_target(scene, false);
    blit::CoverageClipView short_mask{};
    short_mask.coverage = std::span<const std::uint16_t>(scene.mask.data(), 10U);
    short_mask.width = 8U;
    short_mask.height = 8U;
    const blit::BlitClip clip = blit::clip_of_coverage(blit::PixelRect{0, 0, 72, 56}, short_mask);
    const blit::StoreRow row{blit::PixelRect{0, 0, 10, 10}, 0xff00ff00U};
    if (blit::store(target, clip, std::span<const blit::StoreRow>(&row, 1U)) != blit::BlitStatus::invalid_geometry) {
        std::puts("store accepted a mask too small for its size");
        return false;
    }
    blit::CoverageRow coverage{};
    std::array<std::uint8_t, 4> bytes{255U, 255U, 255U, 255U};
    coverage.coverage.pixels = std::span<const std::uint8_t>(bytes.data(), bytes.size());
    coverage.coverage.width = 4U;
    coverage.coverage.height = 2U;
    coverage.coverage.row_bytes = 4U;
    coverage.colour = blit::StraightColour{255U, 0U, 0U, 255U};
    const blit::BlitClip whole = blit::clip_of_pixels(blit::PixelRect{0, 0, 72, 56});
    const std::array<blit::CoverageRow, 2> two{blit::CoverageRow{}, coverage};
    if (blit::blend_coverage(target, whole, two) != blit::BlitStatus::invalid_geometry) {
        std::puts("blend_coverage accepted coverage short of its rows");
        return false;
    }
    if (scene.candidate != scene.reference) {
        std::puts("a refused blit wrote pixels");
        return false;
    }
    return true;
}

}  // namespace

int main() {
    Scene scene;
    corpus::Sequence sequence;
    const bool passed = check_clip_coverage(scene, sequence) && check_store(scene, sequence) &&
                        check_copy_and_pixels(scene, sequence) && check_over_blocks(scene) &&
                        check_scaled(scene, sequence) && check_scaled_reuse(scene) &&
                        check_coverage(scene, sequence) && check_colour(scene, sequence) && check_polygon(sequence) && check_refusals(scene, sequence);
    if (!passed) return 1;
    std::puts("blit kernels: every case matches the compositor's per-pixel arithmetic");
    return 0;
}
