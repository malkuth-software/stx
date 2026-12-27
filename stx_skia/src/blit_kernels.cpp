// stx_skia's blitters (include/stx_skia/blit_kernels.hpp). The clip coverage,
// the interior bands, the 64-pixel block kernels, the per-column scaled
// samples and the blends are GUI.Forms' shared composite
// (src/core/text/composite/text_composite.cpp and clip_mask.cpp at gui_forms
// 8463af80f), moved here so that there is one implementation; where this file
// says "as the compositor", it names the function there it repeats. The
// store, the affine forms and the scaled coverage are new, built from the
// same pieces.

#include "stx_skia/blit_kernels.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stxlib/math.hpp>

// The block kernels' operands are stack scratch and a source or target run,
// which never overlap (each kernel states it); __restrict (the spelling
// Clang, GCC and MSVC all accept) says so to the compiler.

namespace stx_skia::blit {

// The workspace's storage for polygon_coverage, which PolygonWorkspace keeps
// private.
class PolygonWorkspaceAccess final {
public:
    static std::vector<PolygonEdge>& edges(PolygonWorkspace& workspace) noexcept { return workspace.edges_; }
    static std::vector<std::size_t>& active(PolygonWorkspace& workspace) noexcept { return workspace.active_; }
    static std::vector<PolygonCrossing>& crossings(PolygonWorkspace& workspace) noexcept {
        return workspace.crossings_;
    }
    static std::vector<std::int32_t>& partial(PolygonWorkspace& workspace) noexcept { return workspace.partial_; }
    static std::vector<std::int32_t>& whole_changes(PolygonWorkspace& workspace) noexcept {
        return workspace.whole_changes_;
    }
};

namespace {

constexpr std::int64_t unit = fixed_unit;
constexpr std::int64_t half_unit = fixed_unit / 2;
// Radii above this many device pixels are clamped; corner distance squares
// then stay well inside 64-bit integers.
constexpr std::int64_t radius_limit = 4096 * unit;
// The fixed-point coordinates a prepared clip may hold.
constexpr std::int64_t fixed_limit = static_cast<std::int64_t>(coordinate_limit) * unit;

// ---------------------------------------------------------------------------
// Clip coverage (as the compositor).

bool valid_coordinate(const double value) noexcept {
    const bool valid = std::isfinite(value) && std::abs(value) <= coordinate_limit;
    return valid;
}

bool valid_area(const ClipArea& area) noexcept {
    const bool valid = valid_coordinate(area.x) && valid_coordinate(area.y) && valid_coordinate(area.width) &&
                       valid_coordinate(area.height) && area.width >= 0.0 && area.height >= 0.0;
    return valid;
}

FixedRect fixed_rect(const ClipArea& area) noexcept {
    FixedRect result{};
    result.left = std::llround(area.x * static_cast<double>(unit));
    result.top = std::llround(area.y * static_cast<double>(unit));
    result.right = std::llround((area.x + area.width) * static_cast<double>(unit));
    result.bottom = std::llround((area.y + area.height) * static_cast<double>(unit));
    return result;
}

bool valid_fixed_rect(const FixedRect& rect) noexcept {
    const bool valid = std::abs(rect.left) <= fixed_limit && std::abs(rect.top) <= fixed_limit &&
                       std::abs(rect.right) <= fixed_limit && std::abs(rect.bottom) <= fixed_limit;
    return valid;
}

// Covered length of the pixel span [start, start + unit) inside [low, high).
std::int64_t span_coverage(const std::int64_t start, const std::int64_t low, const std::int64_t high) noexcept {
    const std::int64_t covered = std::min(high, start + unit) - std::max(low, start);
    return std::clamp<std::int64_t>(covered, 0, unit);
}

// Exact covered area of pixel (x, y) inside a rectangle, 0..unit.
std::int64_t area_coverage(const FixedRect& rect, const std::int64_t x, const std::int64_t y) noexcept {
    const std::int64_t horizontal = span_coverage(x * unit, rect.left, rect.right);
    const std::int64_t vertical = span_coverage(y * unit, rect.top, rect.bottom);
    const std::int64_t area = (horizontal * vertical + half_unit) / unit;
    return area;
}

// Floor square root by binary digits: exact and identical on every machine.
std::uint64_t integer_sqrt(std::uint64_t value) noexcept {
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

// Coverage from the pixel centre's distance to one corner arc: half a pixel
// inside the arc is full coverage, half a pixel outside is none.
std::int64_t corner_coverage(const std::int64_t centre_x, const std::int64_t centre_y, const std::int64_t corner_x,
                             const std::int64_t corner_y, const std::int64_t radius) noexcept {
    const std::int64_t dx = centre_x - corner_x;
    const std::int64_t dy = centre_y - corner_y;
    const std::uint64_t squared = static_cast<std::uint64_t>(dx * dx) + static_cast<std::uint64_t>(dy * dy);
    const std::int64_t distance = static_cast<std::int64_t>(integer_sqrt(squared));
    const std::int64_t outside = distance - radius;
    return std::clamp<std::int64_t>(half_unit - outside, 0, unit);
}

std::int64_t rounded_coverage(const RoundedArea& rounded, const std::int64_t x, const std::int64_t y) noexcept {
    const FixedRect& rect = rounded.rect;
    const std::int64_t radius = rounded.radius;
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
    const std::int64_t arc = corner_coverage(centre_x, centre_y, corner_x, corner_y, radius);
    return std::min(area, arc);
}

// A rounded clip's radius in fixed point, held to half its shorter side.
std::int64_t held_radius(const FixedRect& rect, const double radius) noexcept {
    const std::int64_t width = rect.right - rect.left;
    const std::int64_t height = rect.bottom - rect.top;
    const std::int64_t requested = std::llround(radius * static_cast<double>(unit));
    const std::int64_t held = std::clamp<std::int64_t>(requested, 0, std::min({width / 2, height / 2, radius_limit}));
    return held;
}

// The mask's entry at device pixel (x, y), held to a whole unit; 0 outside it.
std::int64_t mask_coverage(const CoverageClipView& mask, const std::int64_t x, const std::int64_t y) noexcept {
    const std::int64_t column = x - mask.left;
    const std::int64_t row = y - mask.top;
    if (column < 0 || row < 0 || column >= static_cast<std::int64_t>(mask.width) ||
        row >= static_cast<std::int64_t>(mask.height)) {
        return 0;
    }
    const std::size_t index = static_cast<std::size_t>(row) * mask.width + static_cast<std::size_t>(column);
    const std::int64_t entry = mask.coverage[index];
    return std::min(entry, unit);
}

// The rectangle's, rounded clips' and mask's coverages of pixel (x, y),
// joined in that order, each product rounded once.
std::int64_t prepared_clip_coverage(const BlitClip& clip, const std::int64_t x, const std::int64_t y) noexcept {
    std::int64_t combined = area_coverage(clip.rect, x, y);
    if (combined != 0 && clip.rounded.has_value()) {
        const std::int64_t rounded = rounded_coverage(*clip.rounded, x, y);
        combined = (combined * rounded + half_unit) / unit;
        if (combined != 0 && clip.outer_rounded.has_value()) {
            const std::int64_t outer = rounded_coverage(*clip.outer_rounded, x, y);
            combined = (combined * outer + half_unit) / unit;
        }
    }
    if (combined != 0 && clip.mask.has_value()) {
        const std::int64_t masked = mask_coverage(*clip.mask, x, y);
        combined = (combined * masked + half_unit) / unit;
    }
    return combined;
}

FixedRect intersect_fixed(const FixedRect& first, const FixedRect& second) noexcept {
    FixedRect result{};
    result.left = std::max(first.left, second.left);
    result.top = std::max(first.top, second.top);
    result.right = std::min(first.right, second.right);
    result.bottom = std::min(first.bottom, second.bottom);
    return result;
}

// The fixed-point rectangle no pixel outside of has clip coverage: the clip
// rectangle within every rounded rectangle and the mask's pixels.
FixedRect clip_limit(const BlitClip& clip) noexcept {
    FixedRect limit = clip.rect;
    if (clip.rounded.has_value()) limit = intersect_fixed(limit, (*clip.rounded).rect);
    if (clip.rounded.has_value() && clip.outer_rounded.has_value()) {
        limit = intersect_fixed(limit, (*clip.outer_rounded).rect);
    }
    if (clip.mask.has_value()) {
        const CoverageClipView& mask = *clip.mask;
        FixedRect reach{};
        reach.left = mask.left * unit;
        reach.top = mask.top * unit;
        reach.right = reach.left + static_cast<std::int64_t>(mask.width) * unit;
        reach.bottom = reach.top + static_cast<std::int64_t>(mask.height) * unit;
        limit = intersect_fixed(limit, reach);
    }
    return limit;
}

// Whether a mask fits its entries and the coordinate limit.
bool valid_mask(const CoverageClipView& mask) noexcept {
    const std::uint64_t area = static_cast<std::uint64_t>(mask.width) * static_cast<std::uint64_t>(mask.height);
    const std::int64_t limit = static_cast<std::int64_t>(coordinate_limit);
    const bool valid = area <= mask.coverage.size() && std::abs(mask.left) <= limit && std::abs(mask.top) <= limit &&
                       mask.width <= maximum_extent && mask.height <= maximum_extent;
    return valid;
}

// Whether every blitter may read `clip`: its rectangles within the fixed-point
// limit, its radii not negative, its mask within its entries.
bool valid_clip(const BlitClip& clip) noexcept {
    if (!valid_fixed_rect(clip.rect)) return false;
    if (clip.rounded.has_value()) {
        if (!valid_fixed_rect((*clip.rounded).rect) || (*clip.rounded).radius < 0) return false;
        if (clip.outer_rounded.has_value() &&
            (!valid_fixed_rect((*clip.outer_rounded).rect) || (*clip.outer_rounded).radius < 0)) {
            return false;
        }
    }
    if (clip.mask.has_value() && !valid_mask(*clip.mask)) return false;
    return true;
}

std::int64_t floor_pixel(const std::int64_t fixed) noexcept {
    std::int64_t quotient = fixed / unit;
    if (fixed % unit != 0 && fixed < 0) --quotient;
    return quotient;
}

std::int64_t ceil_pixel(const std::int64_t fixed) noexcept {
    std::int64_t quotient = fixed / unit;
    if (fixed % unit != 0 && fixed > 0) ++quotient;
    return quotient;
}

// The pixels of [left, right) x [top, bottom) whose clip coverage is a whole
// unit (as the compositor's ClipInterior): rows [band_top, band_bottom) are
// interior across [inner_left, inner_right), the other interior rows only
// across [band_left, band_right), the columns clear of the corners. Nested
// rounded clips narrow the bands to both clips' corners, which may leave out
// interior pixels; they take the exact per-pixel path.
struct ClipInterior final {
    std::int64_t inner_left{};
    std::int64_t inner_right{};
    std::int64_t inner_top{};
    std::int64_t inner_bottom{};
    std::int64_t band_left{};
    std::int64_t band_right{};
    std::int64_t band_top{};
    std::int64_t band_bottom{};
};

// Narrows the bands to the columns and rows whose pixel centres lie outside
// one rounded rectangle's corner squares.
void clear_of_corners(ClipInterior& interior, const RoundedArea& rounded) noexcept {
    const FixedRect& rect = rounded.rect;
    const std::int64_t radius = rounded.radius;
    if (radius == 0) return;
    const std::int64_t first_column = ceil_pixel(rect.left + radius - half_unit);
    const std::int64_t end_column = floor_pixel(rect.right - radius - half_unit) + 1;
    const std::int64_t first_row = ceil_pixel(rect.top + radius - half_unit);
    const std::int64_t end_row = floor_pixel(rect.bottom - radius - half_unit) + 1;
    const std::int64_t band_left = std::max(interior.band_left, first_column);
    interior.band_left = std::clamp(band_left, interior.inner_left, interior.inner_right);
    const std::int64_t band_right = std::min(interior.band_right, end_column);
    interior.band_right = std::clamp(band_right, interior.band_left, interior.inner_right);
    const std::int64_t band_top = std::max(interior.band_top, first_row);
    interior.band_top = std::clamp(band_top, interior.inner_top, interior.inner_bottom);
    const std::int64_t band_bottom = std::min(interior.band_bottom, end_row);
    interior.band_bottom = std::clamp(band_bottom, interior.band_top, interior.inner_bottom);
}

// The blit's extent in device pixels, [left, right) x [top, bottom).
struct Extent final {
    std::int64_t left{};
    std::int64_t top{};
    std::int64_t right{};
    std::int64_t bottom{};
};

ClipInterior clip_interior(const BlitClip& clip, const FixedRect& limit, const Extent& extent) noexcept {
    ClipInterior interior{};
    interior.inner_left = std::min(extent.right, std::max(extent.left, ceil_pixel(limit.left)));
    interior.inner_right = std::max(interior.inner_left, std::min(extent.right, floor_pixel(limit.right)));
    interior.inner_top = std::min(extent.bottom, std::max(extent.top, ceil_pixel(limit.top)));
    interior.inner_bottom = std::max(interior.inner_top, std::min(extent.bottom, floor_pixel(limit.bottom)));
    interior.band_left = interior.inner_left;
    interior.band_right = interior.inner_right;
    interior.band_top = interior.inner_top;
    interior.band_bottom = interior.inner_bottom;
    if (clip.rounded.has_value()) clear_of_corners(interior, *clip.rounded);
    if (clip.rounded.has_value() && clip.outer_rounded.has_value()) clear_of_corners(interior, *clip.outer_rounded);
    return interior;
}

// Columns [from, to) of one row; empty when from >= to.
struct ColumnSpan final {
    std::int64_t from{};
    std::int64_t to{};
};

ColumnSpan interior_span(const ClipInterior& interior, const std::int64_t y) noexcept {
    ColumnSpan span{};
    if (y < interior.inner_top || y >= interior.inner_bottom) return span;
    const bool whole_row = y >= interior.band_top && y < interior.band_bottom;
    span.from = whole_row ? interior.inner_left : interior.band_left;
    span.to = whole_row ? interior.inner_right : interior.band_right;
    return span;
}

// The first run of columns within [from, to) of row y whose mask entries are
// a whole unit; an empty run at `to` when there is none.
ColumnSpan full_mask_run(const CoverageClipView& mask, const std::int64_t y, const std::int64_t from,
                         const std::int64_t to) noexcept {
    ColumnSpan run{to, to};
    std::int64_t x = from;
    while (x < to && mask_coverage(mask, x, y) != unit) ++x;
    run.from = x;
    while (x < to && mask_coverage(mask, x, y) == unit) ++x;
    run.to = x;
    return run;
}

// The extent a source placed over [left, right) x [top, bottom) reaches
// within the clip's limit and the target.
Extent blit_extent(const BlitTarget& target, const FixedRect& limit, const std::int64_t left, const std::int64_t top,
                   const std::int64_t right, const std::int64_t bottom) noexcept {
    Extent extent{};
    extent.left = std::max<std::int64_t>({0, floor_pixel(limit.left), left});
    extent.top = std::max<std::int64_t>({0, floor_pixel(limit.top), top});
    extent.right = std::min<std::int64_t>({static_cast<std::int64_t>(target.width), ceil_pixel(limit.right), right});
    extent.bottom =
        std::min<std::int64_t>({static_cast<std::int64_t>(target.height), ceil_pixel(limit.bottom), bottom});
    return extent;
}

// ---------------------------------------------------------------------------
// Pixels.

// BGRA8 as a little-endian word: blue is the low byte, red at bit 16.
constexpr std::uint32_t shift_red = 16U;
constexpr std::uint32_t shift_green = 8U;
constexpr std::uint32_t shift_blue = 0U;
constexpr std::uint32_t shift_alpha = 24U;
constexpr std::uint32_t opaque_alpha = 0xff000000U;

std::uint8_t* target_pixel(const BlitTarget& target, const std::int64_t x, const std::int64_t y) noexcept {
    std::uint8_t* const pixel =
        target.pixels + static_cast<std::size_t>(y) * target.row_bytes + static_cast<std::size_t>(x) * 4U;
    return pixel;
}

std::uint32_t load_word(const std::uint8_t* const bytes) noexcept {
    std::uint32_t word = 0U;
    std::memcpy(&word, bytes, sizeof(word));
    return word;
}

void store_word(std::uint8_t* const bytes, const std::uint32_t word) noexcept {
    std::memcpy(bytes, &word, sizeof(word));
}

std::uint32_t channel_of(const std::uint32_t word, const std::uint32_t shift) noexcept {
    const std::uint32_t channel = (word >> shift) & 255U;
    return channel;
}

std::uint32_t join_word(const std::uint32_t red, const std::uint32_t green, const std::uint32_t blue,
                        const std::uint32_t alpha) noexcept {
    const std::uint32_t word = (red << shift_red) | (green << shift_green) | (blue << shift_blue) |
                               (alpha << shift_alpha);
    return word;
}

// Whether every row of a source lies inside its bytes: the last row starts at
// (height - 1) * row_bytes and needs `row_pixel_bytes`.
bool rows_fit(const std::size_t size, const std::size_t row_bytes, const std::uint32_t height,
              const std::size_t row_pixel_bytes) noexcept {
    if (row_bytes < row_pixel_bytes || size < row_pixel_bytes || row_bytes == 0U) return false;
    const std::size_t last_row = static_cast<std::size_t>(height) - 1U;
    const std::size_t room = size - row_pixel_bytes;
    const bool fits = last_row <= room / row_bytes;
    return fits;
}

bool valid_pixel_source(const PixelSource& source) noexcept {
    if (source.width > maximum_extent || source.height > maximum_extent) return false;
    if (source.width == 0U || source.height == 0U) return true;
    const bool fits =
        rows_fit(source.pixels.size(), source.row_bytes, source.height, static_cast<std::size_t>(source.width) * 4U);
    return fits;
}

bool valid_coverage_source(const CoverageSource& source) noexcept {
    const std::int64_t limit = static_cast<std::int64_t>(coordinate_limit);
    if (source.width > maximum_extent || source.height > maximum_extent || std::abs(source.left) > limit ||
        std::abs(source.top) > limit) {
        return false;
    }
    if (source.width == 0U || source.height == 0U) return true;
    const bool fits = rows_fit(source.pixels.size(), source.row_bytes, source.height, source.width);
    return fits;
}

bool valid_placement(const std::int64_t left, const std::int64_t top) noexcept {
    const std::int64_t limit = static_cast<std::int64_t>(coordinate_limit);
    const bool valid = std::abs(left) <= limit && std::abs(top) <= limit;
    return valid;
}

// The inverse of an affine map, and the map's own entries, for one row.
struct InverseMap final {
    double xx{};
    double xy{};
    double yx{};
    double yy{};
    double tx{};
    double ty{};
};

// Nothing when the map cannot be inverted or an entry is not finite.
std::optional<InverseMap> inverse_of(const AffineMap& map) noexcept {
    const double determinant = map.xx * map.yy - map.xy * map.yx;
    const bool finite = std::isfinite(map.xx) && std::isfinite(map.xy) && std::isfinite(map.yx) &&
                        std::isfinite(map.yy) && std::isfinite(map.tx) && std::isfinite(map.ty) &&
                        std::isfinite(determinant);
    if (!finite || determinant == 0.0) return std::nullopt;
    InverseMap inverse{};
    inverse.xx = map.yy / determinant;
    inverse.xy = -map.xy / determinant;
    inverse.yx = -map.yx / determinant;
    inverse.yy = map.xx / determinant;
    inverse.tx = map.tx;
    inverse.ty = map.ty;
    if (!std::isfinite(inverse.xx) || !std::isfinite(inverse.xy) || !std::isfinite(inverse.yx) ||
        !std::isfinite(inverse.yy)) {
        return std::nullopt;
    }
    return inverse;
}

// The device pixels the map takes [x0, x1] x [y0, y1] onto, rounded out;
// nothing when a corner leaves the coordinate limit.
std::optional<Extent> mapped_extent(const AffineMap& map, const double x0, const double y0, const double x1,
                                    const double y1) noexcept {
    const std::array<double, 4> xs{x0, x1, x0, x1};
    const std::array<double, 4> ys{y0, y0, y1, y1};
    double low_x = 0.0;
    double low_y = 0.0;
    double high_x = 0.0;
    double high_y = 0.0;
    for (std::size_t corner = 0U; corner < 4U; ++corner) {
        const double device_x = map.xx * xs[corner] + map.xy * ys[corner] + map.tx;
        const double device_y = map.yx * xs[corner] + map.yy * ys[corner] + map.ty;
        if (!valid_coordinate(device_x) || !valid_coordinate(device_y)) return std::nullopt;
        low_x = corner == 0U ? device_x : std::min(low_x, device_x);
        low_y = corner == 0U ? device_y : std::min(low_y, device_y);
        high_x = corner == 0U ? device_x : std::max(high_x, device_x);
        high_y = corner == 0U ? device_y : std::max(high_y, device_y);
    }
    Extent extent{};
    extent.left = static_cast<std::int64_t>(std::floor(low_x));
    extent.top = static_cast<std::int64_t>(std::floor(low_y));
    extent.right = static_cast<std::int64_t>(std::ceil(high_x));
    extent.bottom = static_cast<std::int64_t>(std::ceil(high_y));
    return extent;
}

Extent clip_extent(const Extent& extent, const BlitTarget& target, const FixedRect& limit) noexcept {
    const Extent clipped = blit_extent(target, limit, extent.left, extent.top, extent.right, extent.bottom);
    return clipped;
}

// ---------------------------------------------------------------------------
// The interior's block kernels (as the compositor). Interior pixels are
// worked in blocks of block_pixels through stack scratch: one pass prepares a
// block's operands as bytes and notes whether it is wholly clear or wholly
// opaque, then one flat pass does the arithmetic in 16-bit lanes with no
// decision inside it. The arithmetic is the per-pixel path's exactly, by
// three identities over bytes:
//   rounded_quotient_by_255(v) == (v + 127) / 255 for v in 0..65025;
//   (c * o * 256 + 32640) / 65280 == rounded_quotient_by_255(c * o);
//   (x + (x >> 8)) >> 8 == (x * 257) >> 16 for every 16-bit x (x * 257 / 256
//   is x + x / 256, whose fraction cannot carry past the next multiple of
//   256), so a lane's quotient is one high-half product.

constexpr std::size_t block_pixels = 64U;
constexpr std::size_t block_bytes = block_pixels * 4U;

std::uint16_t lane_quotient_by_255(const std::uint16_t value) noexcept {
#if defined(__x86_64__) || defined(__i386__)
    const std::uint32_t biased = static_cast<std::uint32_t>(value) + 128U;
    const std::uint16_t quotient = static_cast<std::uint16_t>((biased * 257U) >> 16U);
#else
    // As constant_pixels: the shift and add where no 16-bit high product is.
    const std::uint16_t biased = static_cast<std::uint16_t>(value + 128U);
    const std::uint16_t quotient = static_cast<std::uint16_t>((biased + (biased >> 8U)) >> 8U);
#endif
    return quotient;
}

// out[i] = round(in[i] * weight / 255) over `bytes` bytes.
void weight_bytes(const std::uint8_t* __restrict in, std::uint8_t* __restrict out,
                  const std::size_t bytes, const std::uint16_t weight) noexcept {
    for (std::size_t index = 0U; index < bytes; ++index) {
        const std::uint16_t product = static_cast<std::uint16_t>(static_cast<std::uint16_t>(in[index]) * weight);
        out[index] = static_cast<std::uint8_t>(lane_quotient_by_255(product));
    }
}

// target[i] = min(255, added[i] + round(target[i] * remaining[i] / 255)).
void over_bytes(const std::uint8_t* __restrict added, const std::uint8_t* __restrict remaining,
                std::uint8_t* __restrict target, const std::size_t bytes) noexcept {
    for (std::size_t index = 0U; index < bytes; ++index) {
        const std::uint16_t product =
            static_cast<std::uint16_t>(static_cast<std::uint16_t>(target[index]) * remaining[index]);
        const std::uint16_t share = lane_quotient_by_255(product);
        const std::uint16_t sum = static_cast<std::uint16_t>(added[index] + share);
        target[index] = static_cast<std::uint8_t>(std::min<std::uint16_t>(sum, 255U));
    }
}

// target[i] = round((colour[i] * alpha[i] + target[i] * (255 - alpha[i])) / 255).
[[maybe_unused]] void coverage_bytes(const std::uint8_t* __restrict colour, const std::uint8_t* __restrict alpha,
                    std::uint8_t* __restrict target, const std::size_t bytes) noexcept {
    for (std::size_t index = 0U; index < bytes; ++index) {
        const std::uint16_t weight = alpha[index];
        const std::uint16_t remaining = static_cast<std::uint16_t>(255U - weight);
        const std::uint16_t value = static_cast<std::uint16_t>(static_cast<std::uint16_t>(colour[index]) * weight +
                                                               static_cast<std::uint16_t>(target[index]) * remaining);
        target[index] = static_cast<std::uint8_t>(lane_quotient_by_255(value));
    }
}

// coverage_bytes at an alpha fixed per lane (a block wholly covered):
// `added` holds colour * alpha + 128 and `remaining` 255 - alpha, made once
// per row (fill_full_alphas), so a byte costs one product and the quotient's
// high half: target[i] = (added[i] + target[i] * remaining[i]) * 257 >> 16,
// which is coverage_bytes' value by the identities above.
void constant_bytes(const std::uint16_t* __restrict added, const std::uint8_t* __restrict remaining,
                    std::uint8_t* __restrict target, const std::size_t bytes) noexcept {
    for (std::size_t index = 0U; index < bytes; ++index) {
        const std::uint32_t value =
            static_cast<std::uint32_t>(added[index]) + static_cast<std::uint32_t>(target[index]) * remaining[index];
        target[index] = static_cast<std::uint8_t>((static_cast<std::uint16_t>(value) * 257U) >> 16U);
    }
}

// A block's AND and OR of its alphas.
struct BlockAlpha final {
    std::uint32_t every{};
    std::uint32_t any{};
};

// Reduce whole words. Only the top byte matters, so extract it once per block.
BlockAlpha full_block_alpha(const std::uint8_t* source) noexcept {
    std::uint32_t every = 0xffffffffU;
    std::uint32_t any = 0U;
    for (std::size_t index = 0U; index < block_pixels; ++index) {
        const std::uint32_t pixel = load_word(source + index * 4U);
        every &= pixel;
        any |= pixel;
    }
    const BlockAlpha result{every >> shift_alpha, any >> shift_alpha};
    return result;
}

// over_bytes' operands from `pixels` weighted premultiplied words at
// `source`: `added`, cleared where alpha is 0 and with alpha 255 on an opaque
// target, and `remaining`, 255 - alpha in each byte.
inline BlockAlpha prepare_over_block(const std::uint8_t* __restrict source, std::uint8_t* __restrict added,
                                     std::uint8_t* __restrict remaining, const std::size_t pixels,
                                     const bool opaque) noexcept {
    const std::uint32_t forced = opaque ? opaque_alpha : 0U;
    std::uint32_t every = 255U;
    std::uint32_t any = 0U;
    for (std::size_t index = 0U; index < pixels; ++index) {
        const std::uint32_t pixel = load_word(source + index * 4U);
        const std::uint32_t alpha = pixel >> shift_alpha;
        every &= alpha;
        any |= alpha;
        const std::uint32_t kept = alpha == 0U ? 0U : 0xffffffffU;
        const std::uint32_t add = (pixel | forced) & kept;
        const std::uint32_t rest = (255U - alpha) * 0x01010101U;
        store_word(added + index * 4U, add);
        store_word(remaining + index * 4U, rest);
    }
    BlockAlpha result{};
    result.every = every;
    result.any = any;
    return result;
}

struct OverScratch final {
    alignas(64) std::array<std::uint8_t, block_bytes> weighted{};
    alignas(64) std::array<std::uint8_t, block_bytes> added{};
    alignas(64) std::array<std::uint8_t, block_bytes> remaining{};
    alignas(64) std::array<std::uint8_t, block_bytes> sampled{};
};

// `pixels` interior pixels of premultiplied `source` source-over at `opacity`
// onto `target`, block by block: a wholly clear block writes nothing, a
// wholly opaque one is copied. Source and target do not overlap.
void over_row(const std::uint8_t* source, std::uint8_t* target, std::size_t pixels, const std::uint8_t opacity,
              const bool opaque, OverScratch& scratch) noexcept {
    // At full opacity a block can be classified directly from the source.
    // Only mixed blocks need the two blend operands. Keep weighting and
    // partial blocks on the single preparation pass below.
    if (opacity == 255U) {
        while (pixels >= block_pixels) {
            const BlockAlpha alpha = full_block_alpha(source);
            if (alpha.every == 255U) {
                std::memcpy(target, source, block_bytes);
            } else if (alpha.any != 0U) {
                prepare_over_block(source, scratch.added.data(), scratch.remaining.data(), block_pixels, opaque);
                over_bytes(scratch.added.data(), scratch.remaining.data(), target, block_bytes);
            }
            source += block_bytes;
            target += block_bytes;
            pixels -= block_pixels;
        }
    }
    while (pixels != 0U) {
        const std::size_t count = std::min(pixels, block_pixels);
        const std::size_t bytes = count * 4U;
        const std::uint8_t* operand = source;
        if (opacity != 255U) {
            weight_bytes(source, scratch.weighted.data(), bytes, opacity);
            operand = scratch.weighted.data();
        }
        const BlockAlpha alpha =
            prepare_over_block(operand, scratch.added.data(), scratch.remaining.data(), count, opaque);
        if (alpha.every == 255U) {
            std::memcpy(target, operand, bytes);
        } else if (alpha.any != 0U) {
            over_bytes(scratch.added.data(), scratch.remaining.data(), target, bytes);
        }
        source += bytes;
        target += bytes;
        pixels -= count;
    }
}

// A blitter's operands, written before they are read: fill_pattern and
// fill_full_alphas begin every row that reads them, and the weighted and
// alpha bytes are written for each group they serve. A blit made of many
// small rows declares it uninitialized (blend_coverage, blend_colour), so
// its 1.6 KB is not cleared per call.
struct CoverageBlockScratch final {
    alignas(64) std::array<std::uint8_t, block_bytes> pattern;
    alignas(64) std::array<std::uint8_t, block_pixels> weighted;
    alignas(64) std::array<std::uint8_t, block_bytes> alphas;
    // The alpha lanes of a block wholly covered (every weight the colour's
    // alpha), and constant_bytes' operands for it (the pattern times those
    // lanes, plus 128; 255 less them), made once per coverage row
    // (fill_full_alphas, after fill_pattern).
    alignas(64) std::array<std::uint8_t, block_bytes> full_alphas;
    alignas(64) std::array<std::uint16_t, block_bytes> full_added;
    alignas(64) std::array<std::uint8_t, block_bytes> full_remaining;
};

// One weight's alpha lanes: the weight in the colour lanes, and in the alpha
// lane the weight, or on an opaque target 255 where it is not 0.
std::uint32_t alpha_lanes(const std::uint32_t alpha, const bool opaque) noexcept {
    std::uint32_t top = alpha;
    if (opaque) top = alpha == 0U ? 0U : 255U;
    const std::uint32_t lanes = (alpha * 0x00010101U) | (top << shift_alpha);
    return lanes;
}

// The pixels constant_pixels reads its operands for: four (its 16 lanes,
// and a tail of up to three) where it works in vectors, a whole block under
// the scalar profile, where constant_bytes takes the block.
#if defined(SKVX_DISABLE_SIMD)
constexpr std::size_t constant_operand_pixels = block_pixels;
#else
constexpr std::size_t constant_operand_pixels = 4U;
#endif

void fill_full_alphas(CoverageBlockScratch& scratch, const std::uint8_t colour_alpha, const bool opaque) noexcept {
    const std::uint32_t lanes = alpha_lanes(colour_alpha, opaque);
    for (std::size_t index = 0U; index < constant_operand_pixels; ++index) {
        store_word(scratch.full_alphas.data() + index * 4U, lanes);
    }
    for (std::size_t index = 0U; index < constant_operand_pixels * 4U; ++index) {
        const std::uint16_t weight = scratch.full_alphas[index];
        scratch.full_added[index] = static_cast<std::uint16_t>(scratch.pattern[index] * weight + 128U);
        scratch.full_remaining[index] = static_cast<std::uint8_t>(255U - weight);
    }
}

// `pixels` pixels from `target` wholly covered at the fill's alpha:
// constant_bytes over their bytes. The operands repeat every pixel, so four
// pixels' worth (16 lanes) are held as values and each four target pixels
// take one widening, one product, one sum and the quotient's high half; the
// pixels past the last four take constant_bytes. Under the scalar profile
// (SKVX_DISABLE_SIMD, no vectors) every byte takes constant_bytes; the bytes
// are the same.
#if defined(SKVX_DISABLE_SIMD)
void constant_pixels(std::uint8_t* target, const std::size_t pixels, const CoverageBlockScratch& scratch) noexcept {
    std::size_t left = pixels;
    while (left != 0U) {
        const std::size_t count = std::min(left, block_pixels);
        constant_bytes(scratch.full_added.data(), scratch.full_remaining.data(), target, count * 4U);
        target += count * 4U;
        left -= count;
    }
}
#else
using ByteLanes = std::uint8_t __attribute__((vector_size(16)));
using WordLanes = std::uint16_t __attribute__((vector_size(32)));
using WideLanes = std::uint32_t __attribute__((vector_size(64)));

// constant_bytes' operands for four pixels, held as values.
struct ConstantLanes final {
    WordLanes added{};
    ByteLanes remaining{};
};

ConstantLanes constant_lanes(const CoverageBlockScratch& scratch) noexcept {
    ConstantLanes lanes{};
    std::memcpy(&lanes.added, scratch.full_added.data(), sizeof(lanes.added));
    std::memcpy(&lanes.remaining, scratch.full_remaining.data(), sizeof(lanes.remaining));
    return lanes;
}

// constant_run's operands for a weight other than the colour's alpha (a
// run of one partial coverage): fill_full_alphas' lanes for `weight`, as
// values. The pattern's first four pixels are read (fill_pattern).
ConstantLanes weight_lanes(const CoverageBlockScratch& scratch, const std::uint32_t weight, const bool opaque) noexcept {
    ByteLanes pattern{};
    std::memcpy(&pattern, scratch.pattern.data(), sizeof(pattern));
    std::uint32_t top = weight;
    if (opaque) top = weight == 0U ? 0U : 255U;
    const std::uint8_t colour = static_cast<std::uint8_t>(weight);
    const std::uint8_t alpha = static_cast<std::uint8_t>(top);
    const ByteLanes weights{colour, colour, colour, alpha, colour, colour, colour, alpha,
                            colour, colour, colour, alpha, colour, colour, colour, alpha};
    ConstantLanes lanes{};
    lanes.added = __builtin_convertvector(pattern, WordLanes) * __builtin_convertvector(weights, WordLanes) + 128U;
    lanes.remaining = ByteLanes{} + static_cast<std::uint8_t>(255U) - weights;
    return lanes;
}

// Four target pixels' bytes blended at the lanes' fixed alpha.
ByteLanes constant_step(const ByteLanes bytes, const ConstantLanes& lanes) noexcept {
    // Both factors widened from bytes, so a widening multiply-add (NEON's
    // umlal) can take the sum in one step.
    const WordLanes value =
        lanes.added + __builtin_convertvector(bytes, WordLanes) * __builtin_convertvector(lanes.remaining, WordLanes);
#if defined(__x86_64__) || defined(__i386__)
    // One high-half product (pmulhuw).
    const WideLanes product = __builtin_convertvector(value, WideLanes) * 257U;
    const ByteLanes quotient = __builtin_convertvector(product >> 16U, ByteLanes);
#else
    // NEON and wasm have no 16-bit high product: the shift and add (usra,
    // then shrn on NEON), the same values by the identity above.
    const WordLanes carried = value + (value >> 8U);
    const ByteLanes quotient = __builtin_convertvector(carried >> 8U, ByteLanes);
#endif
    return quotient;
}

// constant_pixels with its operands already held: four pixels a step, and
// the last one to three through the same step on a copy of their bytes.
void constant_run(std::uint8_t* target, const std::size_t pixels, const ConstantLanes& lanes) noexcept {
    const std::size_t groups = pixels / 4U;
    for (std::size_t group = 0U; group < groups; ++group) {
        ByteLanes bytes{};
        std::memcpy(&bytes, target, sizeof(bytes));
        const ByteLanes quotient = constant_step(bytes, lanes);
        std::memcpy(target, &quotient, sizeof(quotient));
        target += sizeof(bytes);
    }
    // The last one to three pixels through the same step, each length its
    // own fixed-size copy: a copy of a varying length (which the compiler
    // makes of a loop of fixed ones too) is a call to memmove per row.
    const std::size_t rest = pixels - groups * 4U;
    if (rest == 0U) return;
    ByteLanes bytes{};
    switch (rest) {
    case 1U: std::memcpy(&bytes, target, 4U); break;
    case 2U: std::memcpy(&bytes, target, 8U); break;
    default: std::memcpy(&bytes, target, 12U); break;
    }
    const ByteLanes quotient = constant_step(bytes, lanes);
    switch (rest) {
    case 1U: std::memcpy(target, &quotient, 4U); break;
    case 2U: std::memcpy(target, &quotient, 8U); break;
    default: std::memcpy(target, &quotient, 12U); break;
    }
}

// Four pixels' coverages weighted and blended over their target bytes:
// coverage_weighted's arithmetic in vectors. A pixel's weight is
// lane_quotient_by_255(coverage x colour alpha) in its colour lanes, and in
// its alpha lane the same, or on an opaque target 255 where it is not 0
// (alpha_lanes); each byte then lane_quotient_by_255(pattern x weight +
// target x (255 - weight)), as coverage_bytes.
using QuadBytes = std::uint8_t __attribute__((vector_size(4)));

ByteLanes weighted_step(const ByteLanes bytes, const WordLanes pattern, const QuadBytes coverage,
                        const std::uint8_t colour_alpha, const bool opaque) noexcept {
    QuadBytes weight = coverage;
    if (colour_alpha != 255U) {
        for (std::size_t lane = 0U; lane < 4U; ++lane) {
            weight[lane] = static_cast<std::uint8_t>(
                lane_quotient_by_255(static_cast<std::uint16_t>(static_cast<std::uint16_t>(coverage[lane]) * colour_alpha)));
        }
    }
    QuadBytes top = weight;
    if (opaque) {
        for (std::size_t lane = 0U; lane < 4U; ++lane) top[lane] = weight[lane] == 0U ? 0U : 255U;
    }
    const ByteLanes lanes = __builtin_shufflevector(weight, top, 0, 0, 0, 4, 1, 1, 1, 5, 2, 2, 2, 6, 3, 3, 3, 7);
    const WordLanes wide = __builtin_convertvector(lanes, WordLanes);
    const WordLanes value = pattern * wide + __builtin_convertvector(bytes, WordLanes) * (WordLanes{} + 255U - wide);
    // rounded_quotient_by_255 lane by lane: the biased value and its sum
    // with its high byte stay within 16 bits (at most 65407).
    const WordLanes biased = value + 128U;
    const ByteLanes quotient = __builtin_convertvector((biased + (biased >> 8U)) >> 8U, ByteLanes);
    return quotient;
}

// coverage_weighted four pixels a step, the last one to three through the
// same step by fixed-size copies.
void weighted_run(const std::uint8_t* coverage, std::uint8_t* target, const std::size_t count,
                  const std::uint8_t colour_alpha, const bool opaque, const CoverageBlockScratch& scratch) noexcept {
    ByteLanes pattern_bytes{};
    std::memcpy(&pattern_bytes, scratch.pattern.data(), sizeof(pattern_bytes));
    const WordLanes pattern = __builtin_convertvector(pattern_bytes, WordLanes);
    const std::size_t groups = count / 4U;
    for (std::size_t group = 0U; group < groups; ++group) {
        QuadBytes quad{};
        std::memcpy(&quad, coverage, sizeof(quad));
        ByteLanes bytes{};
        std::memcpy(&bytes, target, sizeof(bytes));
        const ByteLanes blended = weighted_step(bytes, pattern, quad, colour_alpha, opaque);
        std::memcpy(target, &blended, sizeof(blended));
        coverage += 4U;
        target += 16U;
    }
    const std::size_t rest = count - groups * 4U;
    if (rest == 0U) return;
    QuadBytes quad{};
    ByteLanes bytes{};
    switch (rest) {
    case 1U: std::memcpy(&quad, coverage, 1U); std::memcpy(&bytes, target, 4U); break;
    case 2U: std::memcpy(&quad, coverage, 2U); std::memcpy(&bytes, target, 8U); break;
    default: std::memcpy(&quad, coverage, 3U); std::memcpy(&bytes, target, 12U); break;
    }
    const ByteLanes blended = weighted_step(bytes, pattern, quad, colour_alpha, opaque);
    switch (rest) {
    case 1U: std::memcpy(target, &blended, 4U); break;
    case 2U: std::memcpy(target, &blended, 8U); break;
    default: std::memcpy(target, &blended, 12U); break;
    }
}

void constant_pixels(std::uint8_t* target, const std::size_t pixels, const CoverageBlockScratch& scratch) noexcept {
    constant_run(target, pixels, constant_lanes(scratch));
}
#endif

// A block's coverage bytes ANDed and ORed: 0 in the OR is a clear block, 255
// in the AND a wholly covered one.
struct BlockCoverage final {
    std::uint8_t every{};
    std::uint8_t any{};
};

BlockCoverage block_coverage(const std::uint8_t* __restrict coverage, const std::size_t count) noexcept {
    std::uint8_t every = 255U;
    std::uint8_t any = 0U;
    for (std::size_t index = 0U; index < count; ++index) {
        every = static_cast<std::uint8_t>(every & coverage[index]);
        any = static_cast<std::uint8_t>(any | coverage[index]);
    }
    BlockCoverage result{};
    result.every = every;
    result.any = any;
    return result;
}

// A group of a mixed block: the block is worked in groups this long, each
// sorted again as a block is, so a thin edge through a wide row (a ring's
// side) costs one group, not the block.
constexpr std::size_t group_pixels = 16U;

// The per-byte path for `count` pixels: weights, their lanes, the blend.
void coverage_weighted(const std::uint8_t* coverage, std::uint8_t* target, const std::size_t count,
                       const std::uint8_t colour_alpha, const bool opaque, CoverageBlockScratch& scratch) noexcept {
#if !defined(SKVX_DISABLE_SIMD)
    weighted_run(coverage, target, count, colour_alpha, opaque, scratch);
#else
    const std::uint8_t* weights = coverage;
    if (colour_alpha != 255U) {
        weight_bytes(coverage, scratch.weighted.data(), count, colour_alpha);
        weights = scratch.weighted.data();
    }
    for (std::size_t index = 0U; index < count; ++index) {
        store_word(scratch.alphas.data() + index * 4U, alpha_lanes(weights[index], opaque));
    }
    coverage_bytes(scratch.pattern.data(), scratch.alphas.data(), target, count * 4U);
#endif
}

// `pixels` pixels from `target` wholly covered: the pattern stored when the
// colour is opaque (round((c * 255 + t * 0) / 255) is c in every lane), else
// constant_pixels. One call for a whole run, however long.
// The row store (store's, defined with it below).
void store_run(std::uint8_t* target, std::uint32_t word, std::size_t pixels) noexcept;

void covered_pixels(std::uint8_t* target, std::size_t pixels, const std::uint8_t colour_alpha,
                    const CoverageBlockScratch& scratch) noexcept {
    if (colour_alpha != 255U) {
        constant_pixels(target, pixels, scratch);
        return;
    }
    store_run(target, load_word(scratch.pattern.data()), pixels);
}

// Rows [top, bottom) of columns [left, right) wholly covered: covered_pixels
// row by row, its operands made once for all of them.
void covered_rows(const BlitTarget& target, const std::int64_t left, const std::int64_t top, const std::int64_t right,
                  const std::int64_t bottom, const std::uint8_t colour_alpha,
                  const CoverageBlockScratch& scratch) noexcept {
    if (left >= right || top >= bottom) return;
    const std::size_t pixels = static_cast<std::size_t>(right - left);
    std::uint8_t* row = target_pixel(target, left, top);
    if (colour_alpha == 255U) {
        const std::uint32_t word = load_word(scratch.pattern.data());
        for (std::int64_t y = top; y < bottom; ++y) {
            store_run(row, word, pixels);
            row += target.row_bytes;
        }
        return;
    }
#if defined(SKVX_DISABLE_SIMD)
    for (std::int64_t y = top; y < bottom; ++y) {
        constant_pixels(row, pixels, scratch);
        row += target.row_bytes;
    }
#else
    const ConstantLanes lanes = constant_lanes(scratch);
    for (std::int64_t y = top; y < bottom; ++y) {
        constant_run(row, pixels, lanes);
        row += target.row_bytes;
    }
#endif
}

// A block neither clear nor wholly covered, group by group.
void coverage_mixed_block(const std::uint8_t* coverage, std::uint8_t* target, std::size_t pixels,
                          const std::uint8_t colour_alpha, const bool opaque, CoverageBlockScratch& scratch) noexcept {
    while (pixels != 0U) {
        const std::size_t count = std::min(pixels, group_pixels);
        const BlockCoverage sorted = block_coverage(coverage, count);
        if (sorted.any == 0U) {
            // Clear: nothing written.
        } else if (sorted.every == 255U) {
            covered_pixels(target, count, colour_alpha, scratch);
        } else {
            coverage_weighted(coverage, target, count, colour_alpha, opaque, scratch);
        }
        coverage += count;
        target += count * 4U;
        pixels -= count;
    }
}

// `pixels` interior coverage bytes blended in scratch.pattern's colour onto
// `target` at alpha round(coverage * colour_alpha / 255). A block is sorted
// by its coverage first: a clear one writes nothing; a wholly covered one is
// covered_pixels; the others are sorted again group by group, a mixed group
// taking the per-byte weights. The arithmetic is the same in all three.
void coverage_row(const std::uint8_t* coverage, std::uint8_t* target, std::size_t pixels,
                  const std::uint8_t colour_alpha, const bool opaque, CoverageBlockScratch& scratch) noexcept {
    while (pixels != 0U) {
        const std::size_t count = std::min(pixels, block_pixels);
        const BlockCoverage sorted = block_coverage(coverage, count);
        if (sorted.any == 0U) {
            // Clear: nothing written.
        } else if (sorted.every == 255U) {
            covered_pixels(target, count, colour_alpha, scratch);
        } else {
            coverage_mixed_block(coverage, target, count, colour_alpha, opaque, scratch);
        }
        coverage += count;
        target += count * 4U;
        pixels -= count;
    }
}

// ---------------------------------------------------------------------------
// Coverage with a colour (as the compositor's text path).

struct CoverageBlend final {
    std::uint32_t red{};
    std::uint32_t green{};
    std::uint32_t blue{};
    std::uint32_t alpha{};
    // source-over weights coverage by the colour's alpha; source carries it
    // in the premultiplied colour instead (255 here).
    std::uint32_t colour_alpha{};
    bool opaque{};
    // blue, red, green and alpha in the 16-bit lanes of one word, as
    // blend_coverage_pixel takes a pixel's channels (coverage_blend).
    std::uint64_t lanes{};
};

CoverageBlend coverage_blend(const StraightColour& colour, const CoverageMode mode, const bool opaque) noexcept {
    CoverageBlend blend{};
    const bool source = mode == CoverageMode::source;
    blend.colour_alpha = source ? 255U : colour.alpha;
    blend.red = colour.red;
    blend.green = colour.green;
    blend.blue = colour.blue;
    blend.alpha = 255U;
    if (source) {
        const std::uint32_t alpha = colour.alpha;
        blend.red = rounded_quotient_by_255(colour.red * alpha);
        blend.green = rounded_quotient_by_255(colour.green * alpha);
        blend.blue = rounded_quotient_by_255(colour.blue * alpha);
        blend.alpha = alpha;
    }
    blend.opaque = opaque;
    blend.lanes = static_cast<std::uint64_t>(blend.blue) | (static_cast<std::uint64_t>(blend.red) << 16U) |
                  (static_cast<std::uint64_t>(blend.green) << 32U) | (static_cast<std::uint64_t>(blend.alpha) << 48U);
    return blend;
}

// The pattern's pixels: a mixed group's (coverage_bytes over up to
// group_pixels) and constant_pixels' operands (fill_full_alphas) read it; a
// covered run stores its first word (covered_pixels). Made once per row.
constexpr std::size_t pattern_pixels = std::max(group_pixels, constant_operand_pixels);

void fill_pattern(CoverageBlockScratch& scratch, const CoverageBlend& blend) noexcept {
    const std::uint32_t pattern_alpha = blend.opaque ? 255U : blend.alpha;
    const std::uint32_t word = join_word(blend.red, blend.green, blend.blue, pattern_alpha);
    for (std::size_t pixel = 0U; pixel < pattern_pixels; ++pixel) store_word(scratch.pattern.data() + pixel * 4U, word);
}

// blend_channel in every channel at once: the four channels in the 16-bit
// lanes of one word (blue, red, green, alpha), each product and sum within
// its lane (at most 255 * 255), and rounded_quotient_by_255 lane by lane.
void blend_coverage_pixel(std::uint8_t* const pixel, const CoverageBlend& blend, const std::uint32_t alpha) noexcept {
    constexpr std::uint64_t low_bytes = 0x00FF00FF00FF00FFULL;
    constexpr std::uint64_t halves = 0x0080008000800080ULL;
    const std::uint32_t previous = load_word(pixel);
    const std::uint64_t word = previous;
    const std::uint64_t target = (word | (word << 24U)) & low_bytes;
    const std::uint64_t sum = blend.lanes * alpha + target * (255U - alpha);
    const std::uint64_t biased = sum + halves;
    const std::uint64_t quotient = ((biased + ((biased >> 8U) & low_bytes)) >> 8U) & low_bytes;
    std::uint32_t result = static_cast<std::uint32_t>(quotient | (quotient >> 24U));
    if (blend.opaque) result |= 0xFF000000U;
    store_word(pixel, result);
}

// One rounding for coverage x colour alpha x clip (unit = 256).
std::uint32_t coverage_alpha(const std::uint64_t coverage, const std::uint64_t colour_alpha,
                             const std::uint64_t clipped) noexcept {
    const std::uint32_t alpha = static_cast<std::uint32_t>((coverage * colour_alpha * clipped + 32640U) / 65280U);
    return alpha;
}

// Coverage pixels [from, to) of row y, each weighted by the clip's coverage.
void coverage_edge_span(const CoverageSource& coverage, const BlitTarget& target, const BlitClip& clip,
                        const CoverageBlend& blend, const std::int64_t y, const std::int64_t from,
                        const std::int64_t to) noexcept {
    const std::size_t source_row = static_cast<std::size_t>(y - coverage.top) * coverage.row_bytes;
    for (std::int64_t x = from; x < to; ++x) {
        const std::uint64_t value = coverage.pixels[source_row + static_cast<std::size_t>(x - coverage.left)];
        if (value == 0U) continue;
        const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(clip, x, y));
        if (clipped == 0U) continue;
        const std::uint32_t alpha = coverage_alpha(value, blend.colour_alpha, clipped);
        if (alpha == 0U) continue;
        blend_coverage_pixel(target_pixel(target, x, y), blend, alpha);
    }
}

void coverage_interior_span(const CoverageSource& coverage, const BlitTarget& target, const CoverageBlend& blend,
                            const std::int64_t y, const ColumnSpan& span, CoverageBlockScratch& scratch) noexcept {
    const std::size_t source_offset = static_cast<std::size_t>(y - coverage.top) * coverage.row_bytes +
                                      static_cast<std::size_t>(span.from - coverage.left);
    const std::uint8_t* const run = coverage.pixels.data() + source_offset;
    const std::size_t pixels = static_cast<std::size_t>(span.to - span.from);
    coverage_row(run, target_pixel(target, span.from, y), pixels, static_cast<std::uint8_t>(blend.colour_alpha),
                 target.opaque, scratch);
}

// Interior pixels [gap.from, gap.to) of row y beside or between whole runs:
// a short gap (an antialiased edge, a few pixels) pixel by pixel at the
// clip's whole coverage, a longer one by coverage_interior_span's blocks;
// the same arithmetic (the block kernels are the per-pixel path's).
void coverage_gap(const CoverageSource& coverage, const BlitTarget& target, const CoverageBlend& blend,
                  const std::int64_t y, const ColumnSpan& gap, CoverageBlockScratch& scratch) noexcept {
    constexpr std::int64_t short_gap = static_cast<std::int64_t>(group_pixels);
    if (gap.to - gap.from >= short_gap) {
        coverage_interior_span(coverage, target, blend, y, gap, scratch);
        return;
    }
    const std::size_t source_row = static_cast<std::size_t>(y - coverage.top) * coverage.row_bytes;
    for (std::int64_t x = gap.from; x < gap.to; ++x) {
        const std::uint64_t value = coverage.pixels[source_row + static_cast<std::size_t>(x - coverage.left)];
        if (value == 0U) continue;
        const std::uint32_t alpha = coverage_alpha(value, blend.colour_alpha, static_cast<std::uint64_t>(unit));
        if (alpha == 0U) continue;
        blend_coverage_pixel(target_pixel(target, x, y), blend, alpha);
    }
}

// Row y's interior `span` with the coverage's whole runs (CoverageRow::full)
// from `full_at`: each run within it, past what was drawn, by covered_pixels
// (the coverage there is 255), the columns between by
// coverage_interior_span. Runs of earlier rows, or before the cursor, are
// passed over. Answers the first run past row y.
std::size_t spanned_interior(const CoverageSource& coverage, const BlitTarget& target, const CoverageBlend& blend,
                             const std::int64_t y, const ColumnSpan& span, const std::span<const CoverageSpan> full,
                             std::size_t full_at, CoverageBlockScratch& scratch) noexcept {
    while (full_at < full.size() && full[full_at].y < y) ++full_at;
    std::int64_t cursor = span.from;
    while (full_at < full.size() && full[full_at].y == y) {
        const std::int64_t left = std::max(full[full_at].left, cursor);
        const std::int64_t right = std::min(full[full_at].right, span.to);
        if (left < right) {
            if (cursor < left) coverage_gap(coverage, target, blend, y, ColumnSpan{cursor, left}, scratch);
            covered_pixels(target_pixel(target, left, y), static_cast<std::size_t>(right - left),
                           static_cast<std::uint8_t>(blend.colour_alpha), scratch);
            cursor = right;
        }
        ++full_at;
    }
    if (cursor < span.to) coverage_gap(coverage, target, blend, y, ColumnSpan{cursor, span.to}, scratch);
    return full_at;
}

void draw_coverage_row(const BlitTarget& target, const BlitClip& clip, const CoverageRow& row,
                       CoverageBlockScratch& scratch) noexcept {
    const CoverageSource& coverage = row.coverage;
    const bool source = row.mode == CoverageMode::source;
    if (coverage.width == 0U || coverage.height == 0U || (row.colour.alpha == 0U && !source)) return;
    const FixedRect limit = clip_limit(clip);
    const Extent extent = blit_extent(target, limit, coverage.left, coverage.top,
                                      coverage.left + static_cast<std::int64_t>(coverage.width),
                                      coverage.top + static_cast<std::int64_t>(coverage.height));
    const CoverageBlend blend = coverage_blend(row.colour, row.mode, target.opaque);
    fill_pattern(scratch, blend);
    fill_full_alphas(scratch, static_cast<std::uint8_t>(blend.colour_alpha), target.opaque);
    const ClipInterior interior = clip_interior(clip, limit, extent);
    // The next of the row's whole runs not yet passed.
    std::size_t full_at = 0U;
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        const ColumnSpan span = interior_span(interior, y);
        if (span.from >= span.to) {
            coverage_edge_span(coverage, target, clip, blend, y, extent.left, extent.right);
            continue;
        }
        coverage_edge_span(coverage, target, clip, blend, y, extent.left, span.from);
        if (!clip.mask.has_value() && !row.full.empty()) {
            full_at = spanned_interior(coverage, target, blend, y, span, row.full, full_at, scratch);
        } else if (!clip.mask.has_value()) {
            coverage_interior_span(coverage, target, blend, y, span, scratch);
        } else {
            // Under a mask the interior is the runs of whole mask entries;
            // the pixels between them take the per-pixel path.
            std::int64_t cursor = span.from;
            while (cursor < span.to) {
                const ColumnSpan run = full_mask_run(*clip.mask, y, cursor, span.to);
                coverage_edge_span(coverage, target, clip, blend, y, cursor, run.from);
                if (run.from < run.to) coverage_interior_span(coverage, target, blend, y, run, scratch);
                cursor = run.to;
            }
        }
        coverage_edge_span(coverage, target, clip, blend, y, span.to, extent.right);
    }
}

// ---------------------------------------------------------------------------
// A colour over whole pixels (blend_colour): blend_coverage's arithmetic at a
// coverage of 255 in every pixel, with no coverage made or read. At 255,
// coverage_alpha(255, a, c) is the colour's alpha times the clip, and a whole
// clip gives the alpha itself, (255 * a * 256 + 32640) / 65280 = a: the
// interior is covered_pixels, as coverage_row's wholly covered runs are.

// Pixels [from, to) of row y, each weighted by the clip's coverage.
void colour_edge_span(const BlitTarget& target, const BlitClip& clip, const CoverageBlend& blend, const std::int64_t y,
                      const std::int64_t from, const std::int64_t to) noexcept {
    for (std::int64_t x = from; x < to; ++x) {
        const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(clip, x, y));
        if (clipped == 0U) continue;
        const std::uint32_t alpha = coverage_alpha(255U, blend.colour_alpha, clipped);
        if (alpha == 0U) continue;
        blend_coverage_pixel(target_pixel(target, x, y), blend, alpha);
    }
}

void draw_colour_row(const BlitTarget& target, const BlitClip& clip, const ColourRow& row,
                     CoverageBlockScratch& scratch) noexcept {
    if (row.colour.alpha == 0U) return;
    const FixedRect limit = clip_limit(clip);
    const Extent extent = blit_extent(target, limit, row.rect.left, row.rect.top, row.rect.right, row.rect.bottom);
    const CoverageBlend blend = coverage_blend(row.colour, CoverageMode::source_over, target.opaque);
    fill_pattern(scratch, blend);
    fill_full_alphas(scratch, static_cast<std::uint8_t>(blend.colour_alpha), target.opaque);
    const ClipInterior interior = clip_interior(clip, limit, extent);
    // The rows whose whole width the clip covers (no mask, no rounded corner
    // there, its interior across the extent) in one loop; the rest row by
    // row below.
    std::int64_t whole_top = extent.bottom;
    std::int64_t whole_bottom = extent.bottom;
    if (!clip.mask.has_value() && interior.inner_left <= extent.left && interior.inner_right >= extent.right) {
        whole_top = std::max({extent.top, interior.inner_top, interior.band_top});
        whole_bottom = std::max(whole_top, std::min({extent.bottom, interior.inner_bottom, interior.band_bottom}));
        covered_rows(target, extent.left, whole_top, extent.right, whole_bottom,
                     static_cast<std::uint8_t>(blend.colour_alpha), scratch);
    }
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        if (y == whole_top) {
            y = whole_bottom;
            if (y >= extent.bottom) break;
        }
        const ColumnSpan span = interior_span(interior, y);
        if (span.from >= span.to) {
            colour_edge_span(target, clip, blend, y, extent.left, extent.right);
            continue;
        }
        colour_edge_span(target, clip, blend, y, extent.left, span.from);
        if (!clip.mask.has_value()) {
            covered_pixels(target_pixel(target, span.from, y), static_cast<std::size_t>(span.to - span.from),
                           static_cast<std::uint8_t>(blend.colour_alpha), scratch);
        } else {
            // Under a mask the interior is the runs of whole mask entries;
            // the pixels between them take the per-pixel path.
            std::int64_t cursor = span.from;
            while (cursor < span.to) {
                const ColumnSpan run = full_mask_run(*clip.mask, y, cursor, span.to);
                colour_edge_span(target, clip, blend, y, cursor, run.from);
                if (run.from < run.to) {
                    covered_pixels(target_pixel(target, run.from, y), static_cast<std::size_t>(run.to - run.from),
                                   static_cast<std::uint8_t>(blend.colour_alpha), scratch);
                }
                cursor = run.to;
            }
        }
        colour_edge_span(target, clip, blend, y, span.to, extent.right);
    }
}

// ---------------------------------------------------------------------------
// Bilinear samples (as the compositor's scaled path).

// Where device pixel `shown` (from the shown edge) samples the source along
// one axis, in 1/256 of a source pixel: its centre mapped onto
// `source_length` pixels, less half a pixel. The first texel is
// position >> 8 and the second's weight is position & 255.
std::int64_t sample_position(const std::int64_t shown, const std::uint32_t source_length,
                             const std::uint32_t shown_length) noexcept {
    const std::int64_t numerator = (2 * shown + 1) * static_cast<std::int64_t>(source_length) * 256;
    const std::int64_t position = numerator / (2 * static_cast<std::int64_t>(shown_length)) - 128;
    return position;
}

// sample_position along a row without a division per column.
struct SampleStepper final {
    std::int64_t position{};
    std::int64_t remainder{};
    std::int64_t divisor{};
    std::int64_t step_quotient{};
    std::int64_t step_remainder{};
};

SampleStepper sample_stepper(const std::int64_t shown, const std::uint32_t source_length,
                             const std::uint32_t shown_length) noexcept {
    SampleStepper stepper{};
    stepper.divisor = 2 * static_cast<std::int64_t>(shown_length);
    const std::int64_t numerator = (2 * shown + 1) * static_cast<std::int64_t>(source_length) * 256;
    stepper.position = numerator / stepper.divisor - 128;
    stepper.remainder = numerator % stepper.divisor;
    const std::int64_t step = 2 * static_cast<std::int64_t>(source_length) * 256;
    stepper.step_quotient = step / stepper.divisor;
    stepper.step_remainder = step % stepper.divisor;
    return stepper;
}

void advance_sample(SampleStepper& stepper) noexcept {
    stepper.position += stepper.step_quotient;
    stepper.remainder += stepper.step_remainder;
    if (stepper.remainder >= stepper.divisor) {
        stepper.remainder -= stepper.divisor;
        ++stepper.position;
    }
}

// The source's red, green, blue and alpha bytes within a BGRA pixel.
constexpr std::array<std::size_t, 4> source_bytes{2U, 1U, 0U, 3U};

// One source channel at texel (x, y): 0 beyond the source's edges.
std::uint64_t texel_channel(const PixelSource& source, const std::int64_t x, const std::int64_t y,
                            const std::size_t byte) noexcept {
    if (x < 0 || y < 0 || x >= static_cast<std::int64_t>(source.width) ||
        y >= static_cast<std::int64_t>(source.height)) {
        return 0U;
    }
    const std::size_t offset = static_cast<std::size_t>(y) * source.row_bytes + static_cast<std::size_t>(x) * 4U + byte;
    const std::uint64_t channel = source.pixels[offset];
    return channel;
}

// One coverage byte at (x, y) from the coverage's top-left: 0 beyond it.
std::uint64_t coverage_texel(const CoverageSource& source, const std::int64_t x, const std::int64_t y) noexcept {
    if (x < 0 || y < 0 || x >= static_cast<std::int64_t>(source.width) ||
        y >= static_cast<std::int64_t>(source.height)) {
        return 0U;
    }
    const std::size_t offset = static_cast<std::size_t>(y) * source.row_bytes + static_cast<std::size_t>(x);
    const std::uint64_t value = source.pixels[offset];
    return value;
}

// One sample's place: its first texel, the second texel's weight along each
// axis.
struct SamplePoint final {
    std::int64_t texel_x{};
    std::int64_t texel_y{};
    std::uint64_t after{};
    std::uint64_t below{};
};

SamplePoint sample_point(const std::int64_t across, const std::int64_t down) noexcept {
    SamplePoint point{};
    point.texel_x = across >> 8;
    point.texel_y = down >> 8;
    point.after = static_cast<std::uint64_t>(across & 255);
    point.below = static_cast<std::uint64_t>(down & 255);
    return point;
}

// The bilinear premultiplied colour (red, green, blue, alpha) at `point`,
// transparent beyond the source.
std::array<std::uint64_t, 4> sample_colour(const PixelSource& source, const SamplePoint& point) noexcept {
    const std::uint64_t before = 256U - point.after;
    const std::uint64_t above = 256U - point.below;
    std::array<std::uint64_t, 4> colour{};
    for (std::size_t channel = 0U; channel < 4U; ++channel) {
        const std::size_t byte = source_bytes[channel];
        const std::uint64_t upper = texel_channel(source, point.texel_x, point.texel_y, byte) * before +
                                    texel_channel(source, point.texel_x + 1, point.texel_y, byte) * point.after;
        const std::uint64_t lower = texel_channel(source, point.texel_x, point.texel_y + 1, byte) * before +
                                    texel_channel(source, point.texel_x + 1, point.texel_y + 1, byte) * point.after;
        colour[channel] = (upper * above + lower * point.below + 32768U) >> 16U;
    }
    return colour;
}

std::uint64_t sample_coverage(const CoverageSource& source, const SamplePoint& point) noexcept {
    const std::uint64_t before = 256U - point.after;
    const std::uint64_t above = 256U - point.below;
    const std::uint64_t upper = coverage_texel(source, point.texel_x, point.texel_y) * before +
                                coverage_texel(source, point.texel_x + 1, point.texel_y) * point.after;
    const std::uint64_t lower = coverage_texel(source, point.texel_x, point.texel_y + 1) * before +
                                coverage_texel(source, point.texel_x + 1, point.texel_y + 1) * point.after;
    const std::uint64_t value = (upper * above + lower * point.below + 32768U) >> 16U;
    return value;
}

// The sample of device pixel (x, y) under `inverse`: its centre mapped back
// onto the source, as a position in 1/256 of a source pixel less half a
// pixel (the scaled form's convention). Nothing when the centre lands outside
// the width x height source, as the scaled form draws only the pixels whose
// centres lie in the shown rectangle.
std::optional<SamplePoint> affine_sample(const InverseMap& inverse, const std::int64_t x, const std::int64_t y,
                                         const std::uint32_t width, const std::uint32_t height) noexcept {
    const double centre_x = static_cast<double>(x) + 0.5 - inverse.tx;
    const double centre_y = static_cast<double>(y) + 0.5 - inverse.ty;
    const double u = inverse.xx * centre_x + inverse.xy * centre_y;
    const double v = inverse.yx * centre_x + inverse.yy * centre_y;
    const bool inside = u >= 0.0 && u < static_cast<double>(width) && v >= 0.0 && v < static_cast<double>(height);
    if (!inside) return std::nullopt;
    const std::int64_t across = static_cast<std::int64_t>(std::floor(u * 256.0)) - 128;
    const std::int64_t down = static_cast<std::int64_t>(std::floor(v * 256.0)) - 128;
    const SamplePoint point = sample_point(across, down);
    return point;
}

// ---------------------------------------------------------------------------
// The part blends (as the compositor).

std::uint32_t destination_share(const std::uint32_t destination, const std::uint32_t remaining) noexcept {
    const std::uint32_t share = rounded_quotient_by_255(destination * remaining);
    return share;
}

std::uint32_t weighted_channel(const std::uint64_t channel, const std::uint64_t weight) noexcept {
    const std::uint32_t weighted = static_cast<std::uint32_t>((channel * weight + 32640U) / 65280U);
    return weighted;
}

std::uint32_t straight_fraction(const std::uint32_t channel, const std::uint32_t alpha) noexcept {
    const std::uint64_t scaled = (static_cast<std::uint64_t>(channel) * 65536U + alpha / 2U) / alpha;
    const std::uint32_t fraction = static_cast<std::uint32_t>(std::min<std::uint64_t>(scaled, 65536U));
    return fraction;
}

std::int64_t separable_term(const std::int64_t source, const std::int64_t source_alpha, const std::int64_t destination,
                            const std::int64_t destination_alpha, const Blend blend) noexcept {
    const std::int64_t source_scaled = source * destination_alpha;
    const std::int64_t destination_scaled = destination * source_alpha;
    const std::int64_t both = source_alpha * destination_alpha;
    switch (blend) {
    case Blend::darken: return std::min(source_scaled, destination_scaled);
    case Blend::lighten: return std::max(source_scaled, destination_scaled);
    case Blend::difference: {
        const std::int64_t apart = source_scaled - destination_scaled;
        return apart < 0 ? -apart : apart;
    }
    case Blend::exclusion: return source_scaled + destination_scaled - 2 * source * destination;
    case Blend::hard_light:
    case Blend::overlay: {
        const bool hard = blend == Blend::hard_light;
        const bool lower = hard ? 2 * source <= source_alpha : 2 * destination <= destination_alpha;
        if (lower) return 2 * source * destination;
        const std::int64_t upper = both - 2 * (destination_alpha - destination) * (source_alpha - source);
        return upper;
    }
    case Blend::color_dodge: {
        if (destination == 0) return 0;
        if (source >= source_alpha) return both;
        const std::int64_t room = source_alpha - source;
        const std::int64_t dodged = (destination * source_alpha * source_alpha + room / 2) / room;
        return std::min(both, dodged);
    }
    case Blend::color_burn: {
        if (destination >= destination_alpha) return both;
        if (source == 0) return 0;
        const std::int64_t burned =
            ((destination_alpha - destination) * source_alpha * source_alpha + source / 2) / source;
        return both - std::min(both, burned);
    }
    case Blend::soft_light: {
        if (source_alpha == 0 || destination_alpha == 0) return 0;
        const std::uint32_t backdrop =
            straight_fraction(static_cast<std::uint32_t>(destination), static_cast<std::uint32_t>(destination_alpha));
        const std::uint32_t straight =
            straight_fraction(static_cast<std::uint32_t>(source), static_cast<std::uint32_t>(source_alpha));
        const std::int64_t blended = static_cast<std::int64_t>(soft_light_term(backdrop, straight));
        const std::int64_t term = (both * blended + 32768) >> 16;
        return term;
    }
    case Blend::source_over:
    case Blend::plus:
    case Blend::multiply:
    case Blend::screen:
    case Blend::copy: break;
    default:
        // A value outside the enumeration takes the fallback after the switch.
        break;
    }
    // Any other mode joins as multiply.
    return source * destination;
}

std::uint32_t separable_channel(const std::uint32_t source, const std::uint32_t source_alpha,
                                const std::uint32_t destination, const std::uint32_t destination_alpha,
                                const Blend blend) noexcept {
    const std::uint32_t product = source * destination;
    if (blend == Blend::screen) {
        const std::uint32_t screened = source + destination - (product + 127U) / 255U;
        return std::min(255U, screened);
    }
    std::int64_t term = product;
    if (blend != Blend::multiply) term = separable_term(source, source_alpha, destination, destination_alpha, blend);
    const std::int64_t kept = static_cast<std::int64_t>(source * (255U - destination_alpha)) +
                              static_cast<std::int64_t>(destination * (255U - source_alpha)) + term;
    const std::int64_t joined = (std::max<std::int64_t>(kept, 0) + 127) / 255;
    const std::uint32_t clamped = static_cast<std::uint32_t>(std::min<std::int64_t>(joined, 255));
    return clamped;
}

bool separable_blend(const Blend blend) noexcept {
    const bool separable = blend != Blend::source_over && blend != Blend::plus && blend != Blend::copy;
    return separable;
}

std::uint32_t separable_pixel(const std::uint32_t previous, const std::array<std::uint32_t, 4>& source,
                              const bool opaque, const Blend blend) noexcept {
    const std::uint32_t destination_alpha = channel_of(previous, shift_alpha);
    const std::uint32_t out_red =
        separable_channel(source[0], source[3], channel_of(previous, shift_red), destination_alpha, blend);
    const std::uint32_t out_green =
        separable_channel(source[1], source[3], channel_of(previous, shift_green), destination_alpha, blend);
    const std::uint32_t out_blue =
        separable_channel(source[2], source[3], channel_of(previous, shift_blue), destination_alpha, blend);
    std::uint32_t out_alpha = 255U;
    if (!opaque) {
        const std::uint32_t joined = source[3] + destination_alpha - (source[3] * destination_alpha + 127U) / 255U;
        out_alpha = std::min(255U, joined);
    }
    const std::uint32_t joined_pixel = join_word(out_red, out_green, out_blue, out_alpha);
    return joined_pixel;
}

// The target replaced by the premultiplied source at `weight` (copy).
std::uint32_t copied_pixel(const std::uint32_t previous, const std::array<std::uint64_t, 4>& colour,
                           const std::uint64_t weight, const bool opaque) noexcept {
    const std::uint64_t kept = 65280U - weight;
    const std::uint32_t out_red =
        std::min(255U, weighted_channel(colour[0], weight) + weighted_channel(channel_of(previous, shift_red), kept));
    const std::uint32_t out_green = std::min(
        255U, weighted_channel(colour[1], weight) + weighted_channel(channel_of(previous, shift_green), kept));
    const std::uint32_t out_blue =
        std::min(255U, weighted_channel(colour[2], weight) + weighted_channel(channel_of(previous, shift_blue), kept));
    std::uint32_t out_alpha = 255U;
    if (!opaque) {
        out_alpha = std::min(
            255U, weighted_channel(colour[3], weight) + weighted_channel(channel_of(previous, shift_alpha), kept));
    }
    const std::uint32_t copied = join_word(out_red, out_green, out_blue, out_alpha);
    return copied;
}

// One premultiplied source pixel joined to a target pixel at `weight`
// (opacity 0..255 times clip coverage 0..256).
void blend_part_pixel(std::uint8_t* const pixel, const std::array<std::uint64_t, 4>& colour,
                      const std::uint64_t weight, const bool opaque, const Blend blend) noexcept {
    const std::uint32_t previous = load_word(pixel);
    if (blend == Blend::copy) {
        store_word(pixel, copied_pixel(previous, colour, weight, opaque));
        return;
    }
    const std::uint32_t alpha = weighted_channel(colour[3], weight);
    if (alpha == 0U) return;
    const std::uint32_t red = weighted_channel(colour[0], weight);
    const std::uint32_t green = weighted_channel(colour[1], weight);
    const std::uint32_t blue = weighted_channel(colour[2], weight);
    if (separable_blend(blend)) {
        const std::array<std::uint32_t, 4> source{red, green, blue, alpha};
        store_word(pixel, separable_pixel(previous, source, opaque, blend));
        return;
    }
    if (blend == Blend::plus) {
        const std::uint32_t sum_red = std::min(255U, red + channel_of(previous, shift_red));
        const std::uint32_t sum_green = std::min(255U, green + channel_of(previous, shift_green));
        const std::uint32_t sum_blue = std::min(255U, blue + channel_of(previous, shift_blue));
        std::uint32_t sum_alpha = 255U;
        if (!opaque) sum_alpha = std::min(255U, alpha + channel_of(previous, shift_alpha));
        store_word(pixel, join_word(sum_red, sum_green, sum_blue, sum_alpha));
        return;
    }
    const std::uint32_t remaining = 255U - alpha;
    const std::uint32_t out_red = std::min(255U, red + destination_share(channel_of(previous, shift_red), remaining));
    const std::uint32_t out_green =
        std::min(255U, green + destination_share(channel_of(previous, shift_green), remaining));
    const std::uint32_t out_blue =
        std::min(255U, blue + destination_share(channel_of(previous, shift_blue), remaining));
    std::uint32_t out_alpha = 255U;
    if (!opaque) out_alpha = std::min(255U, alpha + destination_share(channel_of(previous, shift_alpha), remaining));
    store_word(pixel, join_word(out_red, out_green, out_blue, out_alpha));
}

std::array<std::uint64_t, 4> word_colour(const std::uint32_t word) noexcept {
    const std::array<std::uint64_t, 4> colour{channel_of(word, shift_red), channel_of(word, shift_green),
                                              channel_of(word, shift_blue), channel_of(word, shift_alpha)};
    return colour;
}

// ---------------------------------------------------------------------------
// Pixels unscaled (as the compositor's unscaled part raster).

std::array<std::uint64_t, 4> source_colour(const PixelSource& source, const std::size_t offset) noexcept {
    const std::array<std::uint64_t, 4> colour{source.pixels[offset + source_bytes[0]],
                                              source.pixels[offset + source_bytes[1]],
                                              source.pixels[offset + source_bytes[2]],
                                              source.pixels[offset + source_bytes[3]]};
    return colour;
}

void pixels_edge_span(const PixelsRow& row, const BlitTarget& target, const BlitClip& clip, const std::int64_t y,
                      const std::int64_t from, const std::int64_t to) noexcept {
    const PixelSource& source = row.source;
    const bool skip_transparent = row.blend != Blend::copy;
    const std::uint64_t opacity_weight = row.opacity;
    const std::size_t source_row = static_cast<std::size_t>(y - row.top) * source.row_bytes;
    for (std::int64_t x = from; x < to; ++x) {
        const std::size_t offset = source_row + static_cast<std::size_t>(x - row.left) * 4U;
        const std::array<std::uint64_t, 4> colour = source_colour(source, offset);
        if (skip_transparent && colour[3] == 0U) continue;
        const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(clip, x, y));
        if (clipped == 0U) continue;
        blend_part_pixel(target_pixel(target, x, y), colour, opacity_weight * clipped, target.opaque, row.blend);
    }
}

void pixels_blend_span(const PixelsRow& row, const BlitTarget& target, const std::int64_t y, const std::int64_t from,
                       const std::int64_t to) noexcept {
    const PixelSource& source = row.source;
    const bool skip_transparent = row.blend != Blend::copy;
    const std::uint64_t weight = static_cast<std::uint64_t>(row.opacity) * static_cast<std::uint64_t>(unit);
    const std::size_t source_row = static_cast<std::size_t>(y - row.top) * source.row_bytes;
    for (std::int64_t x = from; x < to; ++x) {
        const std::size_t offset = source_row + static_cast<std::size_t>(x - row.left) * 4U;
        const std::array<std::uint64_t, 4> colour = source_colour(source, offset);
        if (skip_transparent && colour[3] == 0U) continue;
        blend_part_pixel(target_pixel(target, x, y), colour, weight, target.opaque, row.blend);
    }
}

void pixels_over_span(const PixelsRow& row, const BlitTarget& target, const std::int64_t y, const ColumnSpan& span,
                      const bool copy, OverScratch& scratch) noexcept {
    const PixelSource& source = row.source;
    const std::size_t source_offset = static_cast<std::size_t>(y - row.top) * source.row_bytes +
                                      static_cast<std::size_t>(span.from - row.left) * 4U;
    const std::uint8_t* const run = source.pixels.data() + source_offset;
    std::uint8_t* const destination = target_pixel(target, span.from, y);
    const std::size_t pixels = static_cast<std::size_t>(span.to - span.from);
    if (copy) {
        std::memcpy(destination, run, pixels * 4U);
        return;
    }
    over_row(run, destination, pixels, row.opacity, target.opaque, scratch);
}

void draw_pixels_row(const BlitTarget& target, const BlitClip& clip, const PixelsRow& row,
                     OverScratch& scratch) noexcept {
    const PixelSource& source = row.source;
    if (source.width == 0U || source.height == 0U || row.opacity == 0U) return;
    const FixedRect limit = clip_limit(clip);
    const Extent extent = blit_extent(target, limit, row.left, row.top,
                                      row.left + static_cast<std::int64_t>(source.width),
                                      row.top + static_cast<std::int64_t>(source.height));
    const ClipInterior interior = clip_interior(clip, limit, extent);
    const bool over = row.blend == Blend::source_over;
    // A solid source is, at full opacity, its own source-over result.
    const bool copy_all = over && row.solid && row.opacity == 255U;
    const PixelRect& solid = row.solid_interior;
    const bool copy_interior = over && !copy_all && row.opacity == 255U && solid.left < solid.right &&
                               solid.top < solid.bottom && solid.left >= 0 && solid.top >= 0 &&
                               solid.right <= static_cast<std::int64_t>(source.width) &&
                               solid.bottom <= static_cast<std::int64_t>(source.height);
    const std::int64_t solid_top = row.top + solid.top;
    const std::int64_t solid_bottom = row.top + solid.bottom;
    const std::int64_t solid_left = row.left + solid.left;
    const std::int64_t solid_right = row.left + solid.right;
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        const ColumnSpan span = interior_span(interior, y);
        if (span.from >= span.to) {
            pixels_edge_span(row, target, clip, y, extent.left, extent.right);
            continue;
        }
        pixels_edge_span(row, target, clip, y, extent.left, span.from);
        const bool interior_row = copy_interior && y >= solid_top && y < solid_bottom;
        std::int64_t cursor = span.from;
        while (cursor < span.to) {
            ColumnSpan run = span;
            if (clip.mask.has_value()) run = full_mask_run(*clip.mask, y, cursor, span.to);
            pixels_edge_span(row, target, clip, y, cursor, run.from);
            if (run.from < run.to && interior_row) {
                const std::int64_t copy_from = std::clamp(solid_left, run.from, run.to);
                const std::int64_t copy_to = std::clamp(solid_right, copy_from, run.to);
                const ColumnSpan before{run.from, copy_from};
                const ColumnSpan copied{copy_from, copy_to};
                const ColumnSpan after{copy_to, run.to};
                if (before.from < before.to) pixels_over_span(row, target, y, before, false, scratch);
                if (copied.from < copied.to) pixels_over_span(row, target, y, copied, true, scratch);
                if (after.from < after.to) pixels_over_span(row, target, y, after, false, scratch);
            } else if (run.from < run.to && over) {
                pixels_over_span(row, target, y, run, copy_all, scratch);
            } else if (run.from < run.to) {
                pixels_blend_span(row, target, y, run.from, run.to);
            }
            cursor = run.to;
        }
        pixels_edge_span(row, target, clip, y, span.to, extent.right);
    }
}

// ---------------------------------------------------------------------------
// Pixels scaled (as the compositor's scaled part raster).

struct ScaledRowSample final {
    std::int64_t down{};
    bool rows_inside{};
};

ScaledRowSample scaled_row(const ScaledPixelsRow& row, const std::uint32_t shown_height, const std::int64_t y) noexcept {
    ScaledRowSample sample{};
    sample.down = sample_position(y - row.top, row.source.height, shown_height);
    const std::int64_t texel_y = sample.down >> 8;
    sample.rows_inside = texel_y >= 0 && texel_y + 1 < static_cast<std::int64_t>(row.source.height);
    return sample;
}

void scaled_edge_span(const ScaledPixelsRow& row, const BlitTarget& target, const BlitClip& clip,
                      const ScaledRowSample& down, const std::int64_t y, const std::int64_t from,
                      const std::int64_t to, const std::uint32_t shown_width) noexcept {
    if (from >= to) return;
    const PixelSource& source = row.source;
    const bool skip_transparent = row.blend != Blend::copy;
    const std::uint64_t opacity_weight = row.opacity;
    SampleStepper column = sample_stepper(from - row.left, source.width, shown_width);
    for (std::int64_t x = from; x < to; ++x) {
        // This column's sample, the stepper moved on before any skip.
        const std::int64_t position = column.position;
        advance_sample(column);
        const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(clip, x, y));
        if (clipped == 0U) continue;
        const SamplePoint point = sample_point(position, down.down);
        std::array<std::uint64_t, 4> colour{};
        if (down.rows_inside && point.texel_x >= 0 && point.texel_x + 1 < static_cast<std::int64_t>(source.width)) {
            const std::size_t upper_offset =
                static_cast<std::size_t>(point.texel_y) * source.row_bytes + static_cast<std::size_t>(point.texel_x) * 4U;
            const std::size_t lower_offset = upper_offset + source.row_bytes;
            const std::uint64_t before = 256U - point.after;
            const std::uint64_t above = 256U - point.below;
            for (std::size_t channel = 0U; channel < 4U; ++channel) {
                const std::size_t byte = source_bytes[channel];
                const std::uint64_t upper = static_cast<std::uint64_t>(source.pixels[upper_offset + byte]) * before +
                                            static_cast<std::uint64_t>(source.pixels[upper_offset + 4U + byte]) *
                                                point.after;
                const std::uint64_t lower = static_cast<std::uint64_t>(source.pixels[lower_offset + byte]) * before +
                                            static_cast<std::uint64_t>(source.pixels[lower_offset + 4U + byte]) *
                                                point.after;
                colour[channel] = (upper * above + lower * point.below + 32768U) >> 16U;
            }
        } else {
            colour = sample_colour(source, point);
        }
        if (skip_transparent && colour[3] == 0U) continue;
        blend_part_pixel(target_pixel(target, x, y), colour, opacity_weight * clipped, target.opaque, row.blend);
    }
}

// Narrows a scaled source's interior to the columns and rows whose samples'
// four texels all lie inside the source.
void keep_whole_samples(ClipInterior& interior, const ScaledPixelsRow& row, const std::uint32_t shown_width,
                        const std::uint32_t shown_height) noexcept {
    const std::int64_t source_width = static_cast<std::int64_t>(row.source.width);
    const std::int64_t source_height = static_cast<std::int64_t>(row.source.height);
    std::int64_t first = interior.inner_left;
    std::int64_t end = interior.inner_right;
    while (first < end && (sample_position(first - row.left, row.source.width, shown_width) >> 8) < 0) ++first;
    while (end > first &&
           (sample_position(end - 1 - row.left, row.source.width, shown_width) >> 8) + 1 >= source_width) {
        --end;
    }
    std::int64_t first_row = interior.inner_top;
    std::int64_t end_row = interior.inner_bottom;
    while (first_row < end_row && (sample_position(first_row - row.top, row.source.height, shown_height) >> 8) < 0) {
        ++first_row;
    }
    while (end_row > first_row &&
           (sample_position(end_row - 1 - row.top, row.source.height, shown_height) >> 8) + 1 >= source_height) {
        --end_row;
    }
    interior.inner_left = first;
    interior.inner_right = end;
    interior.inner_top = first_row;
    interior.inner_bottom = end_row;
    interior.band_left = std::clamp(interior.band_left, interior.inner_left, interior.inner_right);
    interior.band_right = std::clamp(interior.band_right, interior.band_left, interior.inner_right);
    interior.band_top = std::clamp(interior.band_top, interior.inner_top, interior.inner_bottom);
    interior.band_bottom = std::clamp(interior.band_bottom, interior.band_top, interior.inner_bottom);
}

// A source texel index, not a byte offset. The weight is the low eight
// bits of the fixed-point coordinate.
static_assert(maximum_extent <= 65536U);
struct ColumnSample final {
    std::uint16_t texel{};
    std::uint16_t after{};
};

constexpr std::size_t sample_chunk_columns = 128U;

// Each horizontal result has eight fractional bits. The largest value is
// 255 * 256, so keeping it in 16 bits loses nothing before the vertical mix.
using FilteredRow = std::array<std::uint16_t, 4U * sample_chunk_columns>;

// The taps all lie inside this source row. The two scratch rows, the
// column plan and the borrowed source occupy disjoint storage.
void filter_source_row(const std::uint8_t* __restrict source, const ColumnSample* __restrict samples,
                       const std::size_t count, std::uint16_t* __restrict filtered) noexcept {
    for (std::size_t index = 0U; index < count; ++index) {
        const std::size_t at = samples[index].texel * 4U;
        const std::uint32_t after = samples[index].after;
        const std::uint32_t before = 256U - after;
        for (std::size_t channel = 0U; channel < 4U; ++channel) {
            const std::uint32_t mix = source[at + channel] * before + source[at + 4U + channel] * after;
            filtered[index * 4U + channel] = static_cast<std::uint16_t>(mix);
        }
    }
}

// Both rows cover the same columns. Round once after both axes.
void mix_filtered_rows(const std::uint16_t* __restrict upper, const std::uint16_t* __restrict lower,
                       const std::size_t channels, const std::uint32_t below,
                       std::uint8_t* __restrict out) noexcept {
    const std::uint32_t above = 256U - below;
    for (std::size_t index = 0U; index < channels; ++index) {
        const std::uint32_t mix = upper[index] * above + lower[index] * below;
        out[index] = static_cast<std::uint8_t>((mix + 32768U) >> 16U);
    }
}

void scaled_interior(const ScaledPixelsRow& row, const BlitTarget& target, const ClipInterior& interior,
                     const std::uint32_t shown_width, const std::uint32_t shown_height,
                     OverScratch& scratch) noexcept {
    const PixelSource& source = row.source;
    std::array<ColumnSample, sample_chunk_columns> samples{};
    std::array<FilteredRow, 2> filtered{};
    const std::int64_t chunk_columns = static_cast<std::int64_t>(sample_chunk_columns);
    for (std::int64_t chunk_left = interior.inner_left; chunk_left < interior.inner_right;
         chunk_left += chunk_columns) {
        const std::int64_t chunk_right = std::min(chunk_left + chunk_columns, interior.inner_right);
        SampleStepper column = sample_stepper(chunk_left - row.left, source.width, shown_width);
        for (std::int64_t x = chunk_left; x < chunk_right; ++x) {
            ColumnSample& sample = samples[static_cast<std::size_t>(x - chunk_left)];
            sample.texel = static_cast<std::uint16_t>(column.position >> 8);
            sample.after = static_cast<std::uint16_t>(column.position & 255);
            advance_sample(column);
        }
        const std::size_t columns = static_cast<std::size_t>(chunk_right - chunk_left);
        // Parity fixes each source row's slot. On a one-row advance the
        // old lower row is already the new upper row. A jump needs both.
        // Start two rows before zero so even the first pair is filled.
        // Fill the chunk's whole width because a rounded clip may widen.
        std::int64_t last = -2;
        for (std::int64_t y = interior.inner_top; y < interior.inner_bottom; ++y) {
            const ColumnSpan span = interior_span(interior, y);
            const std::int64_t from = std::max(span.from, chunk_left);
            const std::int64_t to = std::min(span.to, chunk_right);
            if (from >= to) continue;
            const std::int64_t down = sample_position(y - row.top, source.height, shown_height);
            const std::int64_t first = down >> 8;
            const std::size_t slot = static_cast<std::size_t>(first) & 1U;
            const std::uint8_t* const source_row = source.pixels.data() +
                                                    static_cast<std::size_t>(first) * source.row_bytes;
            if (first != last) {
                if (first != last + 1) {
                    filter_source_row(source_row, samples.data(), columns, filtered[slot].data());
                }
                filter_source_row(source_row + source.row_bytes, samples.data(), columns, filtered[1U - slot].data());
                last = first;
            }
            const std::uint32_t below = static_cast<std::uint32_t>(down & 255);
            std::size_t offset = static_cast<std::size_t>(from - chunk_left) * 4U;
            std::uint8_t* destination = target_pixel(target, from, y);
            std::size_t pixels = static_cast<std::size_t>(to - from);
            while (pixels != 0U) {
                const std::size_t count = std::min(pixels, block_pixels);
                mix_filtered_rows(filtered[slot].data() + offset, filtered[1U - slot].data() + offset,
                                  count * 4U, below, scratch.sampled.data());
                over_row(scratch.sampled.data(), destination, count, row.opacity, target.opaque, scratch);
                offset += count * 4U;
                destination += count * 4U;
                pixels -= count;
            }
        }
    }
}

void draw_scaled_row(const BlitTarget& target, const BlitClip& clip, const ScaledPixelsRow& row,
                     OverScratch& scratch) noexcept {
    const PixelSource& source = row.source;
    if (source.width == 0U || source.height == 0U || row.opacity == 0U) return;
    const std::uint32_t shown_width = row.shown_width != 0U ? row.shown_width : source.width;
    const std::uint32_t shown_height = row.shown_height != 0U ? row.shown_height : source.height;
    const FixedRect limit = clip_limit(clip);
    const Extent extent = blit_extent(target, limit, row.left, row.top,
                                      row.left + static_cast<std::int64_t>(shown_width),
                                      row.top + static_cast<std::int64_t>(shown_height));
    ClipInterior interior = clip_interior(clip, limit, extent);
    // Under source-over without a mask the interior whose samples lie wholly
    // inside the source takes the block kernels; every other pixel the
    // per-pixel path.
    if (row.blend == Blend::source_over && !clip.mask.has_value()) {
        keep_whole_samples(interior, row, shown_width, shown_height);
    } else {
        interior = ClipInterior{};
    }
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        const ScaledRowSample down = scaled_row(row, shown_height, y);
        const ColumnSpan span = interior_span(interior, y);
        if (span.from >= span.to) {
            scaled_edge_span(row, target, clip, down, y, extent.left, extent.right, shown_width);
            continue;
        }
        scaled_edge_span(row, target, clip, down, y, extent.left, span.from, shown_width);
        scaled_edge_span(row, target, clip, down, y, span.to, extent.right, shown_width);
    }
    scaled_interior(row, target, interior, shown_width, shown_height, scratch);
}

// ---------------------------------------------------------------------------
// Pixels and coverage under a general affine map: the per-pixel path.

void draw_affine_pixels_row(const BlitTarget& target, const BlitClip& clip, const AffinePixelsRow& row,
                            const InverseMap& inverse, const Extent& reach) noexcept {
    const PixelSource& source = row.source;
    const bool skip_transparent = row.blend != Blend::copy;
    const std::uint64_t opacity_weight = row.opacity;
    const Extent extent = clip_extent(reach, target, clip_limit(clip));
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        for (std::int64_t x = extent.left; x < extent.right; ++x) {
            const std::optional<SamplePoint> point = affine_sample(inverse, x, y, source.width, source.height);
            if (!point.has_value()) continue;
            const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(clip, x, y));
            if (clipped == 0U) continue;
            const std::array<std::uint64_t, 4> colour = sample_colour(source, *point);
            if (skip_transparent && colour[3] == 0U) continue;
            blend_part_pixel(target_pixel(target, x, y), colour, opacity_weight * clipped, target.opaque, row.blend);
        }
    }
}

void draw_scaled_coverage_row(const BlitTarget& target, const BlitClip& clip, const ScaledCoverageRow& row) noexcept {
    const CoverageSource& coverage = row.coverage;
    const bool source = row.mode == CoverageMode::source;
    if (coverage.width == 0U || coverage.height == 0U || (row.colour.alpha == 0U && !source)) return;
    const std::uint32_t shown_width = row.shown_width != 0U ? row.shown_width : coverage.width;
    const std::uint32_t shown_height = row.shown_height != 0U ? row.shown_height : coverage.height;
    const Extent extent = blit_extent(target, clip_limit(clip), coverage.left, coverage.top,
                                      coverage.left + static_cast<std::int64_t>(shown_width),
                                      coverage.top + static_cast<std::int64_t>(shown_height));
    const CoverageBlend blend = coverage_blend(row.colour, row.mode, target.opaque);
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        const std::int64_t down = sample_position(y - coverage.top, coverage.height, shown_height);
        if (extent.left >= extent.right) break;
        SampleStepper column = sample_stepper(extent.left - coverage.left, coverage.width, shown_width);
        for (std::int64_t x = extent.left; x < extent.right; ++x) {
            // This column's sample, the stepper moved on before any skip.
            const std::int64_t position = column.position;
            advance_sample(column);
            const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(clip, x, y));
            if (clipped == 0U) continue;
            const std::uint64_t value = sample_coverage(coverage, sample_point(position, down));
            if (value == 0U) continue;
            const std::uint32_t alpha = coverage_alpha(value, blend.colour_alpha, clipped);
            if (alpha == 0U) continue;
            blend_coverage_pixel(target_pixel(target, x, y), blend, alpha);
        }
    }
}

void draw_affine_coverage_row(const BlitTarget& target, const BlitClip& clip, const AffineCoverageRow& row,
                              const InverseMap& inverse, const Extent& reach) noexcept {
    const CoverageSource& coverage = row.coverage;
    const CoverageBlend blend = coverage_blend(row.colour, row.mode, target.opaque);
    const Extent extent = clip_extent(reach, target, clip_limit(clip));
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        for (std::int64_t x = extent.left; x < extent.right; ++x) {
            const std::optional<SamplePoint> point = affine_sample(inverse, x, y, coverage.width, coverage.height);
            if (!point.has_value()) continue;
            const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(clip, x, y));
            if (clipped == 0U) continue;
            const std::uint64_t value = sample_coverage(coverage, *point);
            if (value == 0U) continue;
            const std::uint32_t alpha = coverage_alpha(value, blend.colour_alpha, clipped);
            if (alpha == 0U) continue;
            blend_coverage_pixel(target_pixel(target, x, y), blend, alpha);
        }
    }
}

// The device pixels a source of `width` x `height` can reach under `map`.
std::optional<Extent> affine_reach(const AffineMap& map, const std::uint32_t width, const std::uint32_t height) noexcept {
    const std::optional<Extent> reach =
        mapped_extent(map, 0.0, 0.0, static_cast<double>(width), static_cast<double>(height));
    return reach;
}

// ---------------------------------------------------------------------------
// Store.

// `word` across `pixels` pixels at `target`: the row store.
void store_run(std::uint8_t* target, const std::uint32_t word, const std::size_t pixels) noexcept {
    for (std::size_t index = 0U; index < pixels; ++index) store_word(target + index * 4U, word);
}

// A pixel copied toward `colour` at area-and-clip weight `weight` (0..256).
void store_weighted(std::uint8_t* const pixel, const std::array<std::uint64_t, 4>& colour, const std::int64_t weight,
                    const bool opaque) noexcept {
    if (weight == 0) return;
    const std::uint64_t copy_weight = 255U * static_cast<std::uint64_t>(weight);
    store_word(pixel, copied_pixel(load_word(pixel), colour, copy_weight, opaque));
}

// A store over `rect` (fixed point; whole pixels for store) under `clip`:
// interior runs stored, other pixels copied at area times clip coverage.
void draw_store(const BlitTarget& target, const BlitClip& clip, const FixedRect& rect, const std::uint32_t pixel) noexcept {
    const std::uint32_t word = target.opaque ? (pixel | opaque_alpha) : pixel;
    const std::array<std::uint64_t, 4> colour = word_colour(word);
    const FixedRect clip_reach = clip_limit(clip);
    const FixedRect limit = intersect_fixed(clip_reach, rect);
    const Extent extent = blit_extent(target, limit, floor_pixel(rect.left), floor_pixel(rect.top),
                                      ceil_pixel(rect.right), ceil_pixel(rect.bottom));
    const ClipInterior interior = clip_interior(clip, limit, extent);
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        const ColumnSpan span = interior_span(interior, y);
        std::int64_t cursor = extent.left;
        std::int64_t cursor_end = extent.right;
        if (span.from < span.to) cursor_end = span.from;
        for (std::int64_t x = cursor; x < cursor_end; ++x) {
            const std::int64_t area = area_coverage(rect, x, y);
            const std::int64_t clipped = prepared_clip_coverage(clip, x, y);
            store_weighted(target_pixel(target, x, y), colour, (area * clipped + half_unit) / unit, target.opaque);
        }
        if (span.from >= span.to) continue;
        cursor = span.from;
        while (cursor < span.to) {
            ColumnSpan run = span;
            if (clip.mask.has_value()) run = full_mask_run(*clip.mask, y, cursor, span.to);
            for (std::int64_t x = cursor; x < run.from; ++x) {
                const std::int64_t clipped = prepared_clip_coverage(clip, x, y);
                store_weighted(target_pixel(target, x, y), colour, clipped, target.opaque);
            }
            if (run.from < run.to) {
                store_run(target_pixel(target, run.from, y), word, static_cast<std::size_t>(run.to - run.from));
            }
            cursor = run.to;
        }
        for (std::int64_t x = span.to; x < extent.right; ++x) {
            const std::int64_t area = area_coverage(rect, x, y);
            const std::int64_t clipped = prepared_clip_coverage(clip, x, y);
            store_weighted(target_pixel(target, x, y), colour, (area * clipped + half_unit) / unit, target.opaque);
        }
    }
}

FixedRect fixed_of_pixels(const PixelRect& rect) noexcept {
    FixedRect fixed{};
    fixed.left = rect.left * unit;
    fixed.top = rect.top * unit;
    fixed.right = rect.right * unit;
    fixed.bottom = rect.bottom * unit;
    return fixed;
}

bool valid_pixel_rect(const PixelRect& rect) noexcept {
    const std::int64_t limit = static_cast<std::int64_t>(coordinate_limit);
    const bool valid = std::abs(rect.left) <= limit && std::abs(rect.top) <= limit && std::abs(rect.right) <= limit &&
                       std::abs(rect.bottom) <= limit;
    return valid;
}

// Coverage across one pair of opposite edges at signed distances `near` and
// `far` (fixed point) from the pixel centre: half a pixel plus each,
// combined as a span's covered length, 0..unit.
std::int64_t pair_coverage(const std::int64_t near, const std::int64_t far) noexcept {
    const std::int64_t covered = std::min(near + half_unit, unit) + std::min(far + half_unit, unit) - unit;
    return std::clamp<std::int64_t>(covered, 0, unit);
}

std::int64_t fixed_distance(const double distance) noexcept {
    const double held = std::clamp(distance, -2.0, 2.0);
    const std::int64_t fixed = std::llround(held * static_cast<double>(unit));
    return fixed;
}

void draw_affine_store(const BlitTarget& target, const BlitClip& clip, const AffineStoreRow& row,
                       const InverseMap& inverse, const Extent& reach) noexcept {
    const std::uint32_t word = target.opaque ? (row.pixel | opaque_alpha) : row.pixel;
    const std::array<std::uint64_t, 4> colour = word_colour(word);
    // The length of each local coordinate's gradient in device pixels: a
    // local distance divided by it is a device distance.
    const double u_length = stxlib::math::hypot(inverse.xx, inverse.xy);
    const double v_length = stxlib::math::hypot(inverse.yx, inverse.yy);
    const Extent extent = clip_extent(reach, target, clip_limit(clip));
    const double right = row.rect.x + row.rect.width;
    const double bottom = row.rect.y + row.rect.height;
    for (std::int64_t y = extent.top; y < extent.bottom; ++y) {
        for (std::int64_t x = extent.left; x < extent.right; ++x) {
            const double centre_x = static_cast<double>(x) + 0.5 - inverse.tx;
            const double centre_y = static_cast<double>(y) + 0.5 - inverse.ty;
            const double u = inverse.xx * centre_x + inverse.xy * centre_y;
            const double v = inverse.yx * centre_x + inverse.yy * centre_y;
            const std::int64_t across = pair_coverage(fixed_distance((u - row.rect.x) / u_length),
                                                      fixed_distance((right - u) / u_length));
            const std::int64_t down = pair_coverage(fixed_distance((v - row.rect.y) / v_length),
                                                    fixed_distance((bottom - v) / v_length));
            const std::int64_t area = (across * down + half_unit) / unit;
            if (area == 0) continue;
            const std::int64_t clipped = prepared_clip_coverage(clip, x, y);
            store_weighted(target_pixel(target, x, y), colour, (area * clipped + half_unit) / unit, target.opaque);
        }
    }
}

// ---------------------------------------------------------------------------
// Polygon coverage (as the compositor's clip mask).

bool finite_point(const PolygonPoint& point) noexcept {
    const bool finite = std::isfinite(point.x) && std::isfinite(point.y);
    return finite;
}

bool point_in_range(const PolygonPoint& point) noexcept {
    const bool in_range =
        std::abs(point.x) <= polygon_coordinate_limit && std::abs(point.y) <= polygon_coordinate_limit;
    return in_range;
}

std::int64_t fixed_of(const double value) noexcept {
    const std::int64_t rounded = std::llround(value * static_cast<double>(unit));
    return rounded;
}

std::int64_t floor_quotient(const std::int64_t numerator, const std::int64_t denominator) noexcept {
    std::int64_t quotient = numerator / denominator;
    if (numerator % denominator != 0 && numerator < 0) --quotient;
    return quotient;
}

bool edge_starts_above(const PolygonEdge& first, const PolygonEdge& second) noexcept {
    return first.top_y < second.top_y;
}

bool crossing_before(const PolygonCrossing& first, const PolygonCrossing& second) noexcept {
    if (first.x != second.x) return first.x < second.x;
    return first.winding < second.winding;
}

// The edge from `from` to `to`, appended unless horizontal in fixed point.
// The workspace was checked to hold every edge, so this never grows it.
void append_edge(std::vector<PolygonEdge>& edges, const PolygonPoint& from, const PolygonPoint& to) noexcept {
    const std::int64_t from_x = fixed_of(from.x);
    const std::int64_t from_y = fixed_of(from.y);
    const std::int64_t to_x = fixed_of(to.x);
    const std::int64_t to_y = fixed_of(to.y);
    if (from_y == to_y) return;
    PolygonEdge edge{};
    if (from_y < to_y) {
        edge = PolygonEdge{from_x, from_y, to_x, to_y, 1};
    } else {
        edge = PolygonEdge{to_x, to_y, from_x, from_y, -1};
    }
    edges.push_back(edge);
}

void accumulate_span(std::vector<std::int32_t>& partial, std::vector<std::int32_t>& whole_changes,
                     const std::int64_t start, const std::int64_t end) noexcept {
    const std::int64_t first_pixel = start / unit;
    const std::int64_t last_pixel = end / unit;
    const std::size_t first = static_cast<std::size_t>(first_pixel);
    const std::size_t last = static_cast<std::size_t>(last_pixel);
    if (first == last) {
        partial[first] += static_cast<std::int32_t>(end - start);
        return;
    }
    partial[first] += static_cast<std::int32_t>(unit - (start - first_pixel * unit));
    whole_changes[first + 1U] += 1;
    whole_changes[last] -= 1;
    partial[last] += static_cast<std::int32_t>(end - last_pixel * unit);
}

// A row's coverage means: (partial + whole * unit + sub_rows / 2) / sub_rows per column.
void coverage_means(const std::int32_t* __restrict partial, const std::int32_t* __restrict whole,
                    std::uint16_t* __restrict coverage, const std::size_t width) noexcept {
    constexpr std::int32_t sub_rows = static_cast<std::int32_t>(polygon_sub_rows);
    constexpr std::int32_t whole_unit = static_cast<std::int32_t>(unit);
    for (std::size_t column = 0U; column < width; ++column) {
        const std::int32_t sum = partial[column] + whole[column] * whole_unit;
        coverage[column] = static_cast<std::uint16_t>((sum + sub_rows / 2) / sub_rows);
    }
}

PolygonStatus validate_polygon(const std::span<const PolygonPoint> points, const std::span<const std::size_t> ends,
                               const FillRule rule, const CoverageBounds& bounds, const PolygonWorkspace& workspace,
                               const std::span<std::uint16_t> coverage) noexcept {
    const bool known_rule = rule == FillRule::nonzero || rule == FillRule::even_odd;
    if (!known_rule || bounds.width > maximum_extent || bounds.height > maximum_extent) {
        return PolygonStatus::invalid_geometry;
    }
    const std::size_t area = static_cast<std::size_t>(bounds.width) * static_cast<std::size_t>(bounds.height);
    if (area > coverage.size()) return PolygonStatus::invalid_geometry;
    const double limit = polygon_coordinate_limit;
    const double far_left = static_cast<double>(bounds.left);
    const double far_top = static_cast<double>(bounds.top);
    if (std::abs(far_left) > limit || std::abs(far_top) > limit ||
        std::abs(far_left + static_cast<double>(bounds.width)) > limit ||
        std::abs(far_top + static_cast<double>(bounds.height)) > limit) {
        return PolygonStatus::out_of_range;
    }
    std::size_t start = 0U;
    for (const std::size_t end : ends) {
        if (end < start || end > points.size()) return PolygonStatus::invalid_geometry;
        start = end;
    }
    const std::span<const PolygonPoint> used = points.first(start);
    for (const PolygonPoint& point : used) {
        if (!finite_point(point)) return PolygonStatus::invalid_geometry;
        if (!point_in_range(point)) return PolygonStatus::out_of_range;
    }
    if (start > workspace.point_capacity() || bounds.width > workspace.width_capacity()) {
        return PolygonStatus::workspace_too_small;
    }
    return PolygonStatus::success;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public calls.

bool valid_target(const BlitTarget& target) noexcept {
    const bool valid = target.pixels != nullptr && target.width != 0U && target.height != 0U &&
                       target.width <= maximum_extent && target.height <= maximum_extent &&
                       target.row_bytes >= static_cast<std::size_t>(target.width) * 4U;
    return valid;
}

BlitClip clip_of_pixels(const PixelRect& pixels) noexcept {
    BlitClip clip{};
    clip.rect = fixed_of_pixels(pixels);
    return clip;
}

BlitClip clip_of_coverage(const PixelRect& pixels, const CoverageClipView& mask) noexcept {
    BlitClip clip{};
    clip.rect = fixed_of_pixels(pixels);
    clip.mask = mask;
    return clip;
}

std::optional<BlitClip> clip_of_shape(const ClipShape& shape) noexcept {
    if (!valid_area(shape.rect)) return std::nullopt;
    if (shape.rounded.has_value()) {
        const RoundedClipArea& rounded = *shape.rounded;
        if (!valid_area(rounded.area) || !valid_coordinate(rounded.radius) || rounded.radius < 0.0) {
            return std::nullopt;
        }
        if (shape.outer_rounded.has_value()) {
            const RoundedClipArea& outer = *shape.outer_rounded;
            if (!valid_area(outer.area) || !valid_coordinate(outer.radius) || outer.radius < 0.0) return std::nullopt;
        }
    }
    if (shape.mask.has_value() && !valid_mask(*shape.mask)) return std::nullopt;
    BlitClip clip{};
    clip.rect = fixed_rect(shape.rect);
    if (shape.rounded.has_value()) {
        RoundedArea rounded{};
        rounded.rect = fixed_rect((*shape.rounded).area);
        rounded.radius = held_radius(rounded.rect, (*shape.rounded).radius);
        clip.rounded = rounded;
        // The outer clip is read only beside an inner one.
        if (shape.outer_rounded.has_value()) {
            RoundedArea outer{};
            outer.rect = fixed_rect((*shape.outer_rounded).area);
            outer.radius = held_radius(outer.rect, (*shape.outer_rounded).radius);
            clip.outer_rounded = outer;
        }
    }
    clip.mask = shape.mask;
    return clip;
}

std::uint32_t clip_coverage(const BlitClip& clip, const std::int64_t x, const std::int64_t y) noexcept {
    if (!valid_clip(clip)) return 0U;
    const std::int64_t coverage = prepared_clip_coverage(clip, x, y);
    return static_cast<std::uint32_t>(coverage);
}

bool write_clip_coverage(const BlitClip& clip, const CoverageBounds& bounds,
                         const std::span<std::uint16_t> coverage) noexcept {
    if (bounds.width > maximum_extent || bounds.height > maximum_extent || !valid_clip(clip)) return false;
    if (!valid_placement(bounds.left, bounds.top)) return false;
    const std::size_t area = static_cast<std::size_t>(bounds.width) * static_cast<std::size_t>(bounds.height);
    if (area > coverage.size()) return false;
    const FixedRect limit = clip_limit(clip);
    Extent whole{};
    whole.left = bounds.left;
    whole.top = bounds.top;
    whole.right = bounds.left + static_cast<std::int64_t>(bounds.width);
    whole.bottom = bounds.top + static_cast<std::int64_t>(bounds.height);
    const ClipInterior interior = clip_interior(clip, limit, whole);
    for (std::int64_t y = whole.top; y < whole.bottom; ++y) {
        std::uint16_t* const line = coverage.data() + static_cast<std::size_t>(y - whole.top) * bounds.width;
        const ColumnSpan span = interior_span(interior, y);
        // Only the edge spans require geometric coverage. In the
        // interior the product with full coverage is the mask itself.
        const std::int64_t first = span.from < span.to ? span.from : whole.right;
        const std::int64_t last = span.from < span.to ? span.to : whole.right;
        for (std::int64_t x = whole.left; x < first; ++x) {
            line[x - whole.left] = static_cast<std::uint16_t>(prepared_clip_coverage(clip, x, y));
        }
        if (first < last) {
            if (clip.mask) {
                // clip_limit includes the mask bounds, so this entire
                // span belongs to one contiguous row of the mask.
                const CoverageClipView& mask = *clip.mask;
                const std::size_t start = static_cast<std::size_t>(y - mask.top) * mask.width +
                                          static_cast<std::size_t>(first - mask.left);
                const std::uint16_t* const from = mask.coverage.data() + start;
                for (std::int64_t x = first; x < last; ++x) {
                    line[x - whole.left] = std::min<std::uint16_t>(256U, from[x - first]);
                }
            } else {
                std::fill(line + (first - whole.left), line + (last - whole.left), std::uint16_t{256});
            }
        }
        for (std::int64_t x = last; x < whole.right; ++x) {
            line[x - whole.left] = static_cast<std::uint16_t>(prepared_clip_coverage(clip, x, y));
        }
    }
    return true;
}

bool intersect_coverage(const CoverageBounds& enclosing_bounds, const std::span<const std::uint16_t> enclosing,
                        const CoverageBounds& bounds, const std::span<std::uint16_t> coverage) noexcept {
    const std::uint64_t enclosing_area =
        static_cast<std::uint64_t>(enclosing_bounds.width) * static_cast<std::uint64_t>(enclosing_bounds.height);
    const std::uint64_t area = static_cast<std::uint64_t>(bounds.width) * static_cast<std::uint64_t>(bounds.height);
    if (enclosing_area > enclosing.size() || area > coverage.size()) return false;
    const std::size_t width = bounds.width;
    const std::uint32_t full = static_cast<std::uint32_t>(unit);
    const std::int64_t reach_left = enclosing_bounds.left - bounds.left;
    const std::int64_t reach_right = reach_left + static_cast<std::int64_t>(enclosing_bounds.width);
    const std::size_t first =
        static_cast<std::size_t>(std::clamp<std::int64_t>(reach_left, 0, static_cast<std::int64_t>(width)));
    const std::size_t end = static_cast<std::size_t>(
        std::clamp<std::int64_t>(reach_right, static_cast<std::int64_t>(first), static_cast<std::int64_t>(width)));
    for (std::uint32_t row = 0U; row < bounds.height; ++row) {
        std::uint16_t* const line = coverage.data() + static_cast<std::size_t>(row) * width;
        const std::int64_t enclosing_row = bounds.top + static_cast<std::int64_t>(row) - enclosing_bounds.top;
        if (enclosing_row < 0 || enclosing_row >= static_cast<std::int64_t>(enclosing_bounds.height) || first == end) {
            std::fill(line, line + width, std::uint16_t{0U});
            continue;
        }
        std::fill(line, line + first, std::uint16_t{0U});
        const std::size_t enclosing_offset = static_cast<std::size_t>(enclosing_row) * enclosing_bounds.width +
                                             static_cast<std::size_t>(static_cast<std::int64_t>(first) - reach_left);
        const std::uint16_t* const outer = enclosing.data() + enclosing_offset;
        for (std::size_t column = first; column < end; ++column) {
            const std::uint32_t inner = std::min<std::uint32_t>(line[column], full);
            const std::uint32_t enclosing_value = std::min<std::uint32_t>(outer[column - first], full);
            const std::uint32_t product = inner * enclosing_value + full / 2U;
            line[column] = static_cast<std::uint16_t>(product / full);
        }
        std::fill(line + end, line + width, std::uint16_t{0U});
    }
    return true;
}

void PolygonWorkspace::reserve(const std::size_t points, const std::uint32_t width) {
    // Each contour of n vertices gives at most n edges, so `points` bounds the
    // edges, the active edges and a sample row's crossings.
    edges_.reserve(points);
    active_.reserve(points);
    crossings_.reserve(points);
    partial_.reserve(static_cast<std::size_t>(width) + 1U);
    whole_changes_.reserve(static_cast<std::size_t>(width) + 1U);
    point_capacity_ = std::max(point_capacity_, points);
    width_capacity_ = std::max(width_capacity_, width);
}

std::size_t PolygonWorkspace::point_capacity() const noexcept {
    return point_capacity_;
}

std::uint32_t PolygonWorkspace::width_capacity() const noexcept {
    return width_capacity_;
}

PolygonStatus polygon_coverage(const std::span<const PolygonPoint> points, const std::span<const std::size_t> contour_ends,
                               const FillRule rule, const CoverageBounds& bounds, PolygonWorkspace& workspace,
                               const std::span<std::uint16_t> coverage) noexcept {
    const PolygonStatus valid = validate_polygon(points, contour_ends, rule, bounds, workspace, coverage);
    if (valid != PolygonStatus::success) return valid;
    if (bounds.width == 0U || bounds.height == 0U) return PolygonStatus::success;
    const std::size_t width = bounds.width;
    std::vector<PolygonEdge>& edges = PolygonWorkspaceAccess::edges(workspace);
    std::vector<std::size_t>& active = PolygonWorkspaceAccess::active(workspace);
    std::vector<PolygonCrossing>& crossings = PolygonWorkspaceAccess::crossings(workspace);
    std::vector<std::int32_t>& partial = PolygonWorkspaceAccess::partial(workspace);
    std::vector<std::int32_t>& whole_changes = PolygonWorkspaceAccess::whole_changes(workspace);
    // Within the reserved capacities: none of these allocates.
    edges.clear();
    active.clear();
    crossings.clear();
    partial.assign(width + 1U, 0);
    whole_changes.assign(width + 1U, 0);

    std::size_t start = 0U;
    for (const std::size_t end : contour_ends) {
        if (end > start) {
            for (std::size_t index = start; index + 1U < end; ++index) {
                append_edge(edges, points[index], points[index + 1U]);
            }
            append_edge(edges, points[end - 1U], points[start]);
        }
        start = end;
    }
    std::sort(edges.begin(), edges.end(), &edge_starts_above);

    // Even-odd is inside where the winding count is odd, nonzero where any
    // bit is set.
    const std::int32_t inside_bits = rule == FillRule::even_odd ? 1 : -1;
    const std::int64_t mask_left = bounds.left * unit;
    const std::int64_t mask_right = mask_left + static_cast<std::int64_t>(width) * unit;
    std::size_t next_edge = 0U;
    for (std::uint32_t row = 0U; row < bounds.height; ++row) {
        const std::int64_t row_top = (bounds.top + static_cast<std::int64_t>(row)) * unit;
        const std::int64_t row_bottom = row_top + unit;
        while (next_edge < edges.size() && edges[next_edge].top_y < row_bottom) {
            active.push_back(next_edge);
            ++next_edge;
        }
        std::size_t kept = 0U;
        for (const std::size_t index : active) {
            if (edges[index].bottom_y <= row_top) continue;
            active[kept] = index;
            ++kept;
        }
        active.resize(kept);
        for (std::int64_t band = 0; band < polygon_sub_rows; ++band) {
            const std::int64_t sample_y = row_top + (unit * (2 * band + 1)) / (2 * polygon_sub_rows);
            crossings.clear();
            for (const std::size_t index : active) {
                const PolygonEdge& edge = edges[index];
                if (sample_y < edge.top_y || sample_y >= edge.bottom_y) continue;
                const std::int64_t run = edge.bottom_x - edge.top_x;
                const std::int64_t rise = edge.bottom_y - edge.top_y;
                const std::int64_t x = edge.top_x + floor_quotient(run * (sample_y - edge.top_y), rise);
                crossings.push_back(PolygonCrossing{x, edge.winding});
            }
            std::sort(crossings.begin(), crossings.end(), &crossing_before);
            std::int32_t winding = 0;
            std::int64_t span_start = 0;
            for (const PolygonCrossing& crossing : crossings) {
                const bool was_inside = (winding & inside_bits) != 0;
                winding += crossing.winding;
                const bool is_inside = (winding & inside_bits) != 0;
                if (!was_inside && is_inside) span_start = crossing.x;
                if (!was_inside || is_inside) continue;
                const std::int64_t from = std::clamp(span_start, mask_left, mask_right) - mask_left;
                const std::int64_t to = std::clamp(crossing.x, mask_left, mask_right) - mask_left;
                if (to > from) accumulate_span(partial, whole_changes, from, to);
            }
        }
        // The whole pixels' count per column, a running sum (serial), kept in place; then
        // the means, a loop with no carried value, in 32-bit lanes: a column's sum is at most
        // polygon_sub_rows * unit (4096), so 32 bits hold it and the division by the
        // constant sub-row count is the 64-bit one's quotient.
        std::int32_t whole = 0;
        for (std::size_t column = 0U; column < width; ++column) {
            whole += whole_changes[column];
            whole_changes[column] = whole;
        }
        coverage_means(partial.data(), whole_changes.data(), coverage.data() + static_cast<std::size_t>(row) * width,
                       width);
        std::fill(partial.begin(), partial.end(), 0);
        std::fill(whole_changes.begin(), whole_changes.end(), 0);
    }
    return PolygonStatus::success;
}

std::uint32_t premultiplied_word(const StraightColour& colour) noexcept {
    const std::uint32_t alpha = colour.alpha;
    const std::uint32_t red = rounded_quotient_by_255(colour.red * alpha);
    const std::uint32_t green = rounded_quotient_by_255(colour.green * alpha);
    const std::uint32_t blue = rounded_quotient_by_255(colour.blue * alpha);
    const std::uint32_t word = join_word(red, green, blue, alpha);
    return word;
}

BlitStatus store(const BlitTarget& target, const BlitClip& clip, const std::span<const StoreRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const StoreRow& row : rows) {
        if (!valid_pixel_rect(row.rect)) return BlitStatus::invalid_geometry;
    }
    for (const StoreRow& row : rows) {
        if (row.rect.left >= row.rect.right || row.rect.top >= row.rect.bottom) continue;
        draw_store(target, clip, fixed_of_pixels(row.rect), row.pixel);
    }
    return BlitStatus::success;
}

BlitStatus store_scaled(const BlitTarget& target, const BlitClip& clip,
                        const std::span<const ScaledStoreRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const ScaledStoreRow& row : rows) {
        if (!valid_fixed_rect(row.rect)) return BlitStatus::invalid_geometry;
    }
    for (const ScaledStoreRow& row : rows) {
        if (row.rect.left >= row.rect.right || row.rect.top >= row.rect.bottom) continue;
        draw_store(target, clip, row.rect, row.pixel);
    }
    return BlitStatus::success;
}

BlitStatus store_affine(const BlitTarget& target, const BlitClip& clip,
                        const std::span<const AffineStoreRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const AffineStoreRow& row : rows) {
        if (!valid_area(row.rect) || !inverse_of(row.map).has_value()) return BlitStatus::invalid_geometry;
        const std::optional<Extent> reach =
            mapped_extent(row.map, row.rect.x, row.rect.y, row.rect.x + row.rect.width, row.rect.y + row.rect.height);
        if (!reach.has_value()) return BlitStatus::invalid_geometry;
    }
    for (const AffineStoreRow& row : rows) {
        if (row.rect.width <= 0.0 || row.rect.height <= 0.0) continue;
        const std::optional<InverseMap> inverse = inverse_of(row.map);
        const std::optional<Extent> reach =
            mapped_extent(row.map, row.rect.x, row.rect.y, row.rect.x + row.rect.width, row.rect.y + row.rect.height);
        if (!inverse.has_value() || !reach.has_value()) continue;
        draw_affine_store(target, clip, row, *inverse, *reach);
    }
    return BlitStatus::success;
}

BlitStatus copy_rows(const BlitTarget& target, const BlitClip& clip, const std::span<const CopyRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const CopyRow& row : rows) {
        if (!valid_pixel_source(row.source) || !valid_placement(row.left, row.top)) return BlitStatus::invalid_geometry;
    }
    OverScratch scratch{};
    for (const CopyRow& row : rows) {
        PixelsRow solid{};
        solid.source = row.source;
        solid.left = row.left;
        solid.top = row.top;
        solid.opacity = 255U;
        solid.blend = Blend::source_over;
        solid.solid = true;
        draw_pixels_row(target, clip, solid, scratch);
    }
    return BlitStatus::success;
}

BlitStatus blend_pixels(const BlitTarget& target, const BlitClip& clip, const std::span<const PixelsRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const PixelsRow& row : rows) {
        if (!valid_pixel_source(row.source) || !valid_placement(row.left, row.top)) return BlitStatus::invalid_geometry;
    }
    OverScratch scratch{};
    for (const PixelsRow& row : rows) draw_pixels_row(target, clip, row, scratch);
    return BlitStatus::success;
}

BlitStatus blend_pixels_scaled(const BlitTarget& target, const BlitClip& clip,
                               const std::span<const ScaledPixelsRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const ScaledPixelsRow& row : rows) {
        if (!valid_pixel_source(row.source) || !valid_placement(row.left, row.top) ||
            row.shown_width > maximum_extent || row.shown_height > maximum_extent) {
            return BlitStatus::invalid_geometry;
        }
    }
    OverScratch scratch{};
    for (const ScaledPixelsRow& row : rows) draw_scaled_row(target, clip, row, scratch);
    return BlitStatus::success;
}

BlitStatus blend_pixels_affine(const BlitTarget& target, const BlitClip& clip,
                               const std::span<const AffinePixelsRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const AffinePixelsRow& row : rows) {
        if (!valid_pixel_source(row.source) || !inverse_of(row.map).has_value() ||
            !affine_reach(row.map, row.source.width, row.source.height).has_value()) {
            return BlitStatus::invalid_geometry;
        }
    }
    for (const AffinePixelsRow& row : rows) {
        if (row.source.width == 0U || row.source.height == 0U || row.opacity == 0U) continue;
        const std::optional<InverseMap> inverse = inverse_of(row.map);
        const std::optional<Extent> reach = affine_reach(row.map, row.source.width, row.source.height);
        if (!inverse.has_value() || !reach.has_value()) continue;
        draw_affine_pixels_row(target, clip, row, *inverse, *reach);
    }
    return BlitStatus::success;
}

BlitStatus copy_rows_scaled(const BlitTarget& target, const BlitClip& clip,
                            const std::span<const ScaledCopyRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const ScaledCopyRow& row : rows) {
        if (!valid_pixel_source(row.source) || !valid_placement(row.left, row.top) ||
            row.shown_width > maximum_extent || row.shown_height > maximum_extent) {
            return BlitStatus::invalid_geometry;
        }
    }
    OverScratch scratch{};
    for (const ScaledCopyRow& row : rows) {
        ScaledPixelsRow scaled{};
        scaled.source = row.source;
        scaled.left = row.left;
        scaled.top = row.top;
        scaled.shown_width = row.shown_width;
        scaled.shown_height = row.shown_height;
        draw_scaled_row(target, clip, scaled, scratch);
    }
    return BlitStatus::success;
}

BlitStatus copy_rows_affine(const BlitTarget& target, const BlitClip& clip,
                            const std::span<const AffineCopyRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const AffineCopyRow& row : rows) {
        if (!valid_pixel_source(row.source) || !inverse_of(row.map).has_value() ||
            !affine_reach(row.map, row.source.width, row.source.height).has_value()) {
            return BlitStatus::invalid_geometry;
        }
    }
    for (const AffineCopyRow& row : rows) {
        if (row.source.width == 0U || row.source.height == 0U) continue;
        const std::optional<InverseMap> inverse = inverse_of(row.map);
        const std::optional<Extent> reach = affine_reach(row.map, row.source.width, row.source.height);
        if (!inverse.has_value() || !reach.has_value()) continue;
        AffinePixelsRow affine{};
        affine.source = row.source;
        affine.map = row.map;
        draw_affine_pixels_row(target, clip, affine, *inverse, *reach);
    }
    return BlitStatus::success;
}

namespace {

// ---------------------------------------------------------------------------
// The coverage stream: blend_coverage a reach at a time.

// Columns [from, to) of row y at coverage 255, each weighted by the clip.
void whole_edge_span(const BlitTarget& target, const BlitClip& clip, const CoverageBlend& blend, const std::int64_t y,
                     const std::int64_t from, const std::int64_t to) noexcept {
    for (std::int64_t x = from; x < to; ++x) {
        const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(clip, x, y));
        if (clipped == 0U) continue;
        const std::uint32_t alpha = coverage_alpha(255U, blend.colour_alpha, clipped);
        if (alpha == 0U) continue;
        blend_coverage_pixel(target_pixel(target, x, y), blend, alpha);
    }
}

} // namespace

struct CoverageStream::State final {
    BlitTarget target{};
    BlitClip clip{};
    CoverageBlend blend{};
    Extent extent{};
    ClipInterior interior{};
    bool masked{};
    bool active{};
    CoverageBlockScratch scratch{};
#if !defined(SKVX_DISABLE_SIMD)
    // covered_pixels' operands for a colour that is not opaque, held for
    // every run (begin).
    ConstantLanes lanes{};
#endif
};


CoverageStream::CoverageStream() : state_(std::make_unique<State>()) {}

CoverageStream::~CoverageStream() = default;

CoverageStream::CoverageStream(CoverageStream&&) noexcept = default;

CoverageStream& CoverageStream::operator=(CoverageStream&&) noexcept = default;

bool CoverageStream::begin(const BlitTarget& target, const BlitClip& clip, const StraightColour& colour,
                           const CoverageMode mode, const PixelRect& area) noexcept {
    State& state = *state_;
    state.active = false;
    if (!valid_target(target) || !valid_clip(clip) || !valid_pixel_rect(area)) return false;
    const bool source = mode == CoverageMode::source;
    if (colour.alpha == 0U && !source) return true;
    state.target = target;
    state.clip = clip;
    const FixedRect limit = clip_limit(clip);
    state.extent = blit_extent(target, limit, area.left, area.top, area.right, area.bottom);
    if (state.extent.left >= state.extent.right || state.extent.top >= state.extent.bottom) return true;
    state.blend = coverage_blend(colour, mode, target.opaque);
    fill_pattern(state.scratch, state.blend);
    fill_full_alphas(state.scratch, static_cast<std::uint8_t>(state.blend.colour_alpha), target.opaque);
    state.interior = clip_interior(clip, limit, state.extent);
    state.masked = clip.mask.has_value();
#if !defined(SKVX_DISABLE_SIMD)
    state.lanes = constant_lanes(state.scratch);
#endif
    state.active = true;
    return true;
}

void CoverageStream::run(const std::int64_t y, std::int64_t left, std::int64_t right) noexcept {
    State& state = *state_;
    if (!state.active || y < state.extent.top || y >= state.extent.bottom) return;
    left = std::max(left, state.extent.left);
    right = std::min(right, state.extent.right);
    if (left >= right) return;
    const ColumnSpan span = interior_span(state.interior, y);
    const std::int64_t from = std::max(left, span.from);
    const std::int64_t to = std::min(right, span.to);
    if (from >= to) {
        whole_edge_span(state.target, state.clip, state.blend, y, left, right);
        return;
    }
    whole_edge_span(state.target, state.clip, state.blend, y, left, from);
    const std::uint8_t colour_alpha = static_cast<std::uint8_t>(state.blend.colour_alpha);
    if (!state.masked) {
#if !defined(SKVX_DISABLE_SIMD)
        if (colour_alpha != 255U) {
            constant_run(target_pixel(state.target, from, y), static_cast<std::size_t>(to - from), state.lanes);
        } else {
            covered_pixels(target_pixel(state.target, from, y), static_cast<std::size_t>(to - from), colour_alpha,
                           state.scratch);
        }
#else
        covered_pixels(target_pixel(state.target, from, y), static_cast<std::size_t>(to - from), colour_alpha,
                       state.scratch);
#endif
    } else {
        std::int64_t cursor = from;
        while (cursor < to) {
            const ColumnSpan whole = full_mask_run(*state.clip.mask, y, cursor, to);
            whole_edge_span(state.target, state.clip, state.blend, y, cursor, whole.from);
            if (whole.from < whole.to) {
                covered_pixels(target_pixel(state.target, whole.from, y), static_cast<std::size_t>(whole.to - whole.from),
                               colour_alpha, state.scratch);
            }
            cursor = whole.to;
        }
    }
    whole_edge_span(state.target, state.clip, state.blend, y, to, right);
}

void CoverageStream::rows(std::int64_t top, std::int64_t bottom, std::int64_t left, std::int64_t right) noexcept {
    State& state = *state_;
    if (!state.active) return;
    top = std::max(top, state.extent.top);
    bottom = std::min(bottom, state.extent.bottom);
    left = std::max(left, state.extent.left);
    right = std::min(right, state.extent.right);
    if (top >= bottom || left >= right) return;
    // The rows whose interior spans the run whole, in one loop.
    const ClipInterior& interior = state.interior;
    std::int64_t whole_top = bottom;
    std::int64_t whole_bottom = bottom;
    if (!state.masked && interior.inner_left <= left && interior.inner_right >= right) {
        whole_top = std::min(bottom, std::max({top, interior.inner_top, interior.band_top}));
        whole_bottom = std::max(whole_top, std::min({bottom, interior.inner_bottom, interior.band_bottom}));
        covered_rows(state.target, left, whole_top, right, whole_bottom,
                     static_cast<std::uint8_t>(state.blend.colour_alpha), state.scratch);
    }
    for (std::int64_t y = top; y < bottom; ++y) {
        if (y == whole_top) {
            y = whole_bottom;
            if (y >= bottom) break;
        }
        run(y, left, right);
    }
}

void CoverageStream::constant(const std::int64_t y, std::int64_t left, std::int64_t right,
                              const std::uint8_t coverage) noexcept {
    if (coverage == 255U) {
        run(y, left, right);
        return;
    }
    State& state = *state_;
    if (coverage == 0U || !state.active || y < state.extent.top || y >= state.extent.bottom) return;
    left = std::max(left, state.extent.left);
    right = std::min(right, state.extent.right);
    const ColumnSpan span = state.masked ? ColumnSpan{} : interior_span(state.interior, y);
    const std::uint32_t inside = coverage_alpha(coverage, state.blend.colour_alpha, static_cast<std::uint64_t>(unit));
    for (std::int64_t x = left; x < right; ++x) {
        std::uint32_t alpha = inside;
        if (x < span.from || x >= span.to) {
            const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(state.clip, x, y));
            if (clipped == 0U) continue;
            alpha = coverage_alpha(coverage, state.blend.colour_alpha, clipped);
        }
        if (alpha == 0U) continue;
        blend_coverage_pixel(target_pixel(state.target, x, y), state.blend, alpha);
    }
}

void CoverageStream::runs(const std::int64_t y, std::int64_t left, const std::uint8_t* const coverages,
                          const std::int16_t* const lengths) noexcept {
    State& state = *state_;
    if (!state.active || y < state.extent.top || y >= state.extent.bottom) return;
    // The row's interior once for all its runs; a run of 255 within it is
    // covered_pixels, a partial run's weight made once.
    const ColumnSpan span = state.masked ? ColumnSpan{} : interior_span(state.interior, y);
    std::size_t at = 0U;
    for (;;) {
        const std::int64_t count = lengths[at];
        if (count <= 0) break;
        const std::uint32_t coverage = coverages[at];
        const std::int64_t from = std::max(left, state.extent.left);
        const std::int64_t to = std::min(left + count, state.extent.right);
        if (coverage == 255U && from < to && !state.masked) {
            // A whole run within the row's interior as covered pixels, the
            // span already found; the rest of it weighted by the clip.
            const std::int64_t inner_from = std::max(from, span.from);
            const std::int64_t inner_to = std::min(to, span.to);
            if (inner_from >= inner_to) {
                whole_edge_span(state.target, state.clip, state.blend, y, from, to);
            } else {
                whole_edge_span(state.target, state.clip, state.blend, y, from, inner_from);
                std::uint8_t* const run_start = target_pixel(state.target, inner_from, y);
                const std::size_t run_pixels = static_cast<std::size_t>(inner_to - inner_from);
#if !defined(SKVX_DISABLE_SIMD)
                if (state.blend.colour_alpha != 255U) {
                    constant_run(run_start, run_pixels, state.lanes);
                } else {
                    covered_pixels(run_start, run_pixels, 255U, state.scratch);
                }
#else
                covered_pixels(run_start, run_pixels, static_cast<std::uint8_t>(state.blend.colour_alpha),
                               state.scratch);
#endif
                whole_edge_span(state.target, state.clip, state.blend, y, inner_to, to);
            }
        } else if (coverage == 255U) {
            if (from < to) run(y, from, to);
        } else if (coverage != 0U && from < to) {
            const std::uint32_t inside =
                coverage_alpha(coverage, state.blend.colour_alpha, static_cast<std::uint64_t>(unit));
#if !defined(SKVX_DISABLE_SIMD)
            // A run of four or more within the row's interior: one weight,
            // four pixels a vector step (constant_run at that weight).
            if (to - from >= 4 && from >= span.from && to <= span.to) {
                if (inside != 0U) {
                    constant_run(target_pixel(state.target, from, y), static_cast<std::size_t>(to - from),
                                 weight_lanes(state.scratch, inside, state.blend.opaque));
                }
                at += static_cast<std::size_t>(count);
                left += count;
                continue;
            }
#endif
            std::uint8_t* pixel = target_pixel(state.target, from, y);
            for (std::int64_t x = from; x < to; ++x, pixel += 4) {
                std::uint32_t alpha = inside;
                if (x < span.from || x >= span.to) {
                    const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(state.clip, x, y));
                    if (clipped == 0U) continue;
                    alpha = coverage_alpha(coverage, state.blend.colour_alpha, clipped);
                }
                if (alpha == 0U) continue;
                blend_coverage_pixel(pixel, state.blend, alpha);
            }
        }
        at += static_cast<std::size_t>(count);
        left += count;
    }
}

void CoverageStream::column(const std::int64_t x, std::int64_t top, std::int64_t bottom,
                            const std::uint8_t coverage) noexcept {
    State& state = *state_;
    if (coverage == 0U || !state.active || x < state.extent.left || x >= state.extent.right) return;
    if (coverage == 255U) {
        for (std::int64_t y = top; y < bottom; ++y) run(y, x, x + 1);
        return;
    }
    top = std::max(top, state.extent.top);
    bottom = std::min(bottom, state.extent.bottom);
    // The weight made once; the clip's coverage read only outside its
    // interior.
    const std::uint32_t inside = coverage_alpha(coverage, state.blend.colour_alpha, static_cast<std::uint64_t>(unit));
    std::uint8_t* pixel = top < bottom ? target_pixel(state.target, x, top) : nullptr;
    for (std::int64_t y = top; y < bottom; ++y, pixel += state.target.row_bytes) {
        std::uint32_t alpha = inside;
        const ColumnSpan span = state.masked ? ColumnSpan{} : interior_span(state.interior, y);
        if (x < span.from || x >= span.to) {
            const std::uint64_t clipped = static_cast<std::uint64_t>(prepared_clip_coverage(state.clip, x, y));
            if (clipped == 0U) continue;
            alpha = coverage_alpha(coverage, state.blend.colour_alpha, clipped);
        }
        if (alpha == 0U) continue;
        blend_coverage_pixel(pixel, state.blend, alpha);
    }
}

void CoverageStream::pixels(const std::int64_t y, const std::int64_t left, const std::uint8_t* const coverage,
                            const std::size_t count) noexcept {
    State& state = *state_;
    if (!state.active || y < state.extent.top || y >= state.extent.bottom) return;
    const std::int64_t from = std::max(left, state.extent.left);
    const std::int64_t to = std::min(left + static_cast<std::int64_t>(count), state.extent.right);
    const ColumnSpan span = state.masked ? ColumnSpan{} : interior_span(state.interior, y);
    for (std::int64_t x = from; x < to; ++x) {
        const std::uint64_t value = coverage[static_cast<std::size_t>(x - left)];
        if (value == 0U) continue;
        std::uint64_t clipped = static_cast<std::uint64_t>(unit);
        if (x < span.from || x >= span.to) {
            clipped = static_cast<std::uint64_t>(prepared_clip_coverage(state.clip, x, y));
            if (clipped == 0U) continue;
        }
        const std::uint32_t alpha = coverage_alpha(value, state.blend.colour_alpha, clipped);
        if (alpha == 0U) continue;
        blend_coverage_pixel(target_pixel(state.target, x, y), state.blend, alpha);
    }
}

BlitStatus blend_coverage(const BlitTarget& target, const BlitClip& clip,
                          const std::span<const CoverageRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const CoverageRow& row : rows) {
        if (!valid_coverage_source(row.coverage)) return BlitStatus::invalid_geometry;
    }
    // Not cleared (the build may clear locals by default): every operand is
    // written before it is read (CoverageBlockScratch).
    [[clang::uninitialized]] CoverageBlockScratch scratch;
    for (const CoverageRow& row : rows) draw_coverage_row(target, clip, row, scratch);
    return BlitStatus::success;
}

BlitStatus blend_colour(const BlitTarget& target, const BlitClip& clip, const std::span<const ColourRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const ColourRow& row : rows) {
        if (!valid_pixel_rect(row.rect)) return BlitStatus::invalid_geometry;
    }
    // Not cleared (the build may clear locals by default): every operand is
    // written before it is read (CoverageBlockScratch).
    [[clang::uninitialized]] CoverageBlockScratch scratch;
    for (const ColourRow& row : rows) {
        if (row.rect.left >= row.rect.right || row.rect.top >= row.rect.bottom) continue;
        draw_colour_row(target, clip, row, scratch);
    }
    return BlitStatus::success;
}

BlitStatus blend_coverage_scaled(const BlitTarget& target, const BlitClip& clip,
                                 const std::span<const ScaledCoverageRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const ScaledCoverageRow& row : rows) {
        if (!valid_coverage_source(row.coverage) || row.shown_width > maximum_extent ||
            row.shown_height > maximum_extent) {
            return BlitStatus::invalid_geometry;
        }
    }
    for (const ScaledCoverageRow& row : rows) draw_scaled_coverage_row(target, clip, row);
    return BlitStatus::success;
}

BlitStatus blend_coverage_affine(const BlitTarget& target, const BlitClip& clip,
                                 const std::span<const AffineCoverageRow> rows) noexcept {
    if (!valid_target(target) || !valid_clip(clip)) return BlitStatus::invalid_geometry;
    for (const AffineCoverageRow& row : rows) {
        if (!valid_coverage_source(row.coverage) || !inverse_of(row.map).has_value() ||
            !affine_reach(row.map, row.coverage.width, row.coverage.height).has_value()) {
            return BlitStatus::invalid_geometry;
        }
    }
    for (const AffineCoverageRow& row : rows) {
        const bool source = row.mode == CoverageMode::source;
        if (row.coverage.width == 0U || row.coverage.height == 0U || (row.colour.alpha == 0U && !source)) continue;
        const std::optional<InverseMap> inverse = inverse_of(row.map);
        const std::optional<Extent> reach = affine_reach(row.map, row.coverage.width, row.coverage.height);
        if (!inverse.has_value() || !reach.has_value()) continue;
        draw_affine_coverage_row(target, clip, row, *inverse, *reach);
    }
    return BlitStatus::success;
}

std::uint8_t opacity_byte(const double opacity) noexcept {
    if (!(opacity > 0.0)) return 0U;
    const double clamped = std::min(opacity, 1.0);
    const double scaled = std::floor(clamped * 255.0 + 0.5);
    const std::uint8_t byte = static_cast<std::uint8_t>(scaled);
    return byte;
}

std::uint32_t soft_light_term(const std::uint32_t backdrop, const std::uint32_t source) noexcept {
    const std::int64_t whole = 65536;
    const std::int64_t under = std::min<std::int64_t>(backdrop, whole);
    const std::int64_t over = std::min<std::int64_t>(source, whole);
    std::int64_t blended = 0;
    if (2 * over <= whole) {
        // b - (1 - 2s) * b * (1 - b), with b under and s over.
        const std::int64_t spread = (under * (whole - under)) >> 16;
        blended = under - (((whole - 2 * over) * spread) >> 16);
    } else {
        // b + (2s - 1) * (D(b) - b).
        std::int64_t lifted = 0;
        if (4 * under <= whole) {
            const std::int64_t inner = ((16 * under - 12 * whole) * under) >> 16;
            lifted = (((inner + 4 * whole) * under) >> 16);
        } else {
            lifted = static_cast<std::int64_t>(integer_sqrt(static_cast<std::uint64_t>(under) << 16U));
        }
        blended = under + (((2 * over - whole) * (lifted - under)) >> 16);
    }
    const std::int64_t held = std::clamp<std::int64_t>(blended, 0, whole);
    return static_cast<std::uint32_t>(held);
}

}  // namespace stx_skia::blit