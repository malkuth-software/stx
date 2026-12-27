// stx_skia's gradient fill (include/stx_skia/gradient_kernels.hpp) against a
// per-pixel reference written from the header's contract: each pixel's
// centre placed in the field, its t found (field_position), spread, looked
// up in the ramp (the span holding t, its two nearest samples mixed with an
// 8-bit weight), weighted by the coverage and the clip and blended with the
// shared integer composite. The kernel's chunks, its covered fast path and
// its clip shortcuts must give the reference's bytes exactly.
//
// Every case draws over the same random premultiplied background (row
// padding included, so a write past a row shows), on a target that keeps
// alpha and on an opaque one, for every shape and spread, with ramps of one
// to six stops (hard stops among them), with and without a coverage plane,
// under whole-pixel, fractional and rounded clips, and with fields the same
// along a row (shaded once per row). The field's own places
// are checked at known points (the line's ends, the circle, the focus, the
// quarter turns), and every refusal leaves the target as it was. GUI.Forms'
// kernel lab proves the kernel against the old painter's pixels
// (gui_forms_tests lab/kernel_lab/gradient_proof).

#include "stx_skia/gradient_kernels.hpp"

#include "differential_corpus.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <vector>
#include <stxlib/math.hpp>

namespace blit = stx_skia::blit;
namespace gradient = stx_skia::gradient;

namespace {

constexpr std::uint32_t surface_width = 72U;
constexpr std::uint32_t surface_height = 56U;
constexpr std::size_t surface_row_bytes = static_cast<std::size_t>(surface_width) * 4U + 16U;
constexpr std::size_t surface_bytes = surface_row_bytes * surface_height;
constexpr std::size_t cases_per_shape = 300U;

double unit(corpus::Sequence& sequence) {
    return static_cast<double>(sequence.next()) / 4294967296.0;
}

double between(corpus::Sequence& sequence, const double low, const double high) {
    return low + (high - low) * unit(sequence);
}

std::uint32_t premultiplied_random(corpus::Sequence& sequence) {
    const std::uint32_t alpha = sequence.pick(4U) == 0U ? 255U : sequence.next() & 0xFFU;
    std::uint32_t word = alpha << 24U;
    for (std::uint32_t shift = 0U; shift < 24U; shift += 8U) {
        word |= (alpha == 0U ? 0U : static_cast<std::uint32_t>(sequence.pick(alpha + 1U))) << shift;
    }
    return word;
}

// ---------------------------------------------------------------------------
// The reference.

double spread_reference(const gradient::Spread spread, const double t) {
    switch (spread) {
    case gradient::Spread::pad: return t;
    case gradient::Spread::repeat: return t - std::floor(t);
    case gradient::Spread::reflect: {
        const double folded = t - 2.0 * std::floor(t * 0.5);
        return folded > 1.0 ? 2.0 - folded : folded;
    }
    }
    return t;
}

std::uint32_t ramp_reference(const gradient::Ramp& ramp, const double t) {
    const std::size_t count = ramp.offsets.size();
    if (count == 1U || !(t > static_cast<double>(ramp.offsets[0]))) return ramp.samples[0];
    if (t >= static_cast<double>(ramp.offsets[count - 1U])) return ramp.samples[ramp.samples.size() - 1U];
    std::size_t span = 0U;
    while (t >= static_cast<double>(ramp.offsets[span + 1U])) ++span;
    const double low = static_cast<double>(ramp.offsets[span]);
    const double width = static_cast<double>(ramp.offsets[span + 1U]) - low;
    const double along = (t - low) * (static_cast<double>(gradient::ramp_steps) / width);
    std::uint32_t step = static_cast<std::uint32_t>(along);
    if (step >= gradient::ramp_steps) step = gradient::ramp_steps - 1U;
    const double rest = along - static_cast<double>(step);
    const std::uint32_t weight = std::min(256U, static_cast<std::uint32_t>(rest * 256.0 + 0.5));
    const std::size_t at = span * (static_cast<std::size_t>(gradient::ramp_steps) + 1U) + step;
    const std::uint32_t first = ramp.samples[at];
    const std::uint32_t second = ramp.samples[at + 1U];
    std::uint32_t mixed = 0U;
    for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
        const std::uint32_t a = (first >> shift) & 0xFFU;
        const std::uint32_t b = (second >> shift) & 0xFFU;
        mixed |= ((a * (256U - weight) + b * weight + 128U) >> 8U) << shift;
    }
    return mixed;
}

void blend_reference(std::uint8_t* const pixel, const std::uint32_t colour, const std::uint32_t weight,
                     const bool opaque) {
    std::uint32_t source = colour;
    if (weight != 65280U) {
        source = 0U;
        for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
            source |= ((((colour >> shift) & 0xFFU) * weight + 32640U) / 65280U) << shift;
        }
    }
    const std::uint32_t alpha = source >> 24U;
    if (alpha == 255U) {
        std::memcpy(pixel, &source, 4U);
        return;
    }
    if (source == 0U) return;
    for (std::uint32_t channel = 0U; channel < 4U; ++channel) {
        const std::uint32_t own = (source >> (channel * 8U)) & 0xFFU;
        pixel[channel] = static_cast<std::uint8_t>(own + blit::rounded_quotient_by_255(pixel[channel] * (255U - alpha)));
    }
    if (opaque) pixel[3] = 255U;
}

void fill_reference(const blit::BlitTarget& target, const blit::BlitClip& clip, const gradient::GradientRow& row) {
    for (std::int64_t y = std::max<std::int64_t>(row.area.top, 0); y < row.area.bottom; ++y) {
        for (std::int64_t x = std::max<std::int64_t>(row.area.left, 0); x < row.area.right; ++x) {
            std::uint32_t coverage = 255U;
            if (!row.coverage.pixels.empty()) {
                const std::int64_t column = x - row.coverage.left;
                const std::int64_t line = y - row.coverage.top;
                coverage = column < 0 || line < 0 || column >= static_cast<std::int64_t>(row.coverage.width) ||
                                   line >= static_cast<std::int64_t>(row.coverage.height)
                               ? 0U
                               : row.coverage.pixels[static_cast<std::size_t>(line) * row.coverage.row_bytes +
                                                     static_cast<std::size_t>(column)];
            }
            const std::uint32_t weight = coverage * std::min(256U, blit::clip_coverage(clip, x, y));
            if (weight == 0U) continue;
            const double u = row.field.ux * (static_cast<double>(x) + 0.5) + row.field.uy * (static_cast<double>(y) + 0.5) +
                             row.field.u0;
            const double v = row.field.vx * (static_cast<double>(x) + 0.5) + row.field.vy * (static_cast<double>(y) + 0.5) +
                             row.field.v0;
            const double t = spread_reference(row.field.spread, gradient::field_position(row.field, u, v));
            blend_reference(target.pixels + static_cast<std::size_t>(y) * target.row_bytes + static_cast<std::size_t>(x) * 4U,
                            ramp_reference(row.ramp, t), weight, target.opaque);
        }
    }
}

// ---------------------------------------------------------------------------
// The cases.

struct Made final {
    std::vector<float> offsets;
    std::vector<std::uint32_t> samples;
    std::vector<std::uint8_t> coverage;
    gradient::GradientRow row{};
};

Made make_case(corpus::Sequence& sequence, const gradient::Shape shape) {
    Made made{};
    const std::size_t stops = 1U + sequence.pick(6U);
    double offset = sequence.pick(3U) == 0U ? between(sequence, 0.0, 0.3) : 0.0;
    for (std::size_t index = 0U; index < stops; ++index) {
        if (index > 0U && sequence.pick(5U) != 0U) offset = std::min(1.0, offset + between(sequence, 0.0, 0.5));
        made.offsets.push_back(static_cast<float>(offset));
    }
    made.samples.resize(gradient::ramp_sample_count(stops));
    for (std::uint32_t& sample : made.samples) sample = premultiplied_random(sequence);
    // Runs of equal samples, as a ramp between equal stops has.
    for (std::size_t index = 1U; index < made.samples.size(); ++index) {
        if (sequence.pick(3U) == 0U) made.samples[index] = made.samples[index - 1U];
    }
    gradient::Field& field = made.row.field;
    field.shape = shape;
    field.spread = static_cast<gradient::Spread>(sequence.pick(3U));
    const double scale = between(sequence, 0.005, 0.08);
    const double angle = between(sequence, 0.0, 6.283185307179586);
    field.ux = stxlib::math::cos(angle) * scale;
    field.uy = stxlib::math::sin(angle) * scale;
    field.u0 = between(sequence, -2.0, 2.0);
    field.vx = -stxlib::math::sin(angle) * scale * between(sequence, 0.5, 2.0);
    field.vy = stxlib::math::cos(angle) * scale;
    field.v0 = between(sequence, -2.0, 2.0);
    // A field the same along a row (a gradient across the rows), which the
    // kernel shades once per row.
    if (sequence.pick(4U) == 0U) {
        field.ux = 0.0;
        field.vx = 0.0;
    }
    if (shape == gradient::Shape::focal) {
        const double reach = between(sequence, 0.0, 0.95);
        field.focus_u = stxlib::math::cos(angle * 3.0) * reach;
        field.focus_v = stxlib::math::sin(angle * 3.0) * reach;
        // Half the focal fields start from a circle (SVG 2's fr).
        if (sequence.pick(2U) == 0U) field.focus_radius = between(sequence, 0.0, (1.0 - reach) * 0.9);
    }
    const std::int64_t left = static_cast<std::int64_t>(sequence.pick(surface_width));
    const std::int64_t top = static_cast<std::int64_t>(sequence.pick(surface_height));
    made.row.area = blit::PixelRect{left, top,
                                    std::min<std::int64_t>(surface_width, left + 1 + static_cast<std::int64_t>(sequence.pick(surface_width))),
                                    std::min<std::int64_t>(surface_height, top + 1 + static_cast<std::int64_t>(sequence.pick(surface_height)))};
    if (sequence.pick(2U) == 0U) {
        const std::uint32_t width = 1U + static_cast<std::uint32_t>(sequence.pick(surface_width));
        const std::uint32_t height = 1U + static_cast<std::uint32_t>(sequence.pick(surface_height));
        const std::size_t row_bytes = width + sequence.pick(4U);
        made.coverage.resize(row_bytes * height);
        for (std::uint8_t& byte : made.coverage) {
            const std::size_t kind = sequence.pick(4U);
            byte = kind == 0U ? 0U : kind == 1U ? 255U : static_cast<std::uint8_t>(sequence.next());
        }
        made.row.coverage = blit::CoverageSource{std::span<const std::uint8_t>(made.coverage.data(), made.coverage.size()),
                                                 width, height, row_bytes,
                                                 static_cast<std::int64_t>(sequence.pick(surface_width)) - 8,
                                                 static_cast<std::int64_t>(sequence.pick(surface_height)) - 8};
    }
    made.row.ramp = gradient::Ramp{std::span<const float>(made.offsets.data(), made.offsets.size()),
                                   std::span<const std::uint32_t>(made.samples.data(), made.samples.size())};
    return made;
}

std::optional<blit::BlitClip> make_clip(corpus::Sequence& sequence) {
    switch (sequence.pick(3U)) {
    case 0U: {
        const std::int64_t left = static_cast<std::int64_t>(sequence.pick(surface_width / 2U));
        const std::int64_t top = static_cast<std::int64_t>(sequence.pick(surface_height / 2U));
        return blit::clip_of_pixels(blit::PixelRect{left, top, left + 20 + static_cast<std::int64_t>(sequence.pick(40U)),
                                                    top + 16 + static_cast<std::int64_t>(sequence.pick(30U))});
    }
    case 1U: {
        blit::ClipShape shape{};
        shape.rect = blit::ClipArea{between(sequence, 0.0, 30.0), between(sequence, 0.0, 20.0),
                                    between(sequence, 10.0, 60.0), between(sequence, 10.0, 40.0)};
        return blit::clip_of_shape(shape);
    }
    default: {
        blit::ClipShape shape{};
        shape.rect = blit::ClipArea{0.0, 0.0, static_cast<double>(surface_width), static_cast<double>(surface_height)};
        shape.rounded = blit::RoundedClipArea{
            blit::ClipArea{between(sequence, 0.0, 20.0), between(sequence, 0.0, 15.0), between(sequence, 20.0, 50.0),
                           between(sequence, 20.0, 40.0)},
            between(sequence, 0.0, 12.0)};
        return blit::clip_of_shape(shape);
    }
    }
}

bool check_fills(corpus::Sequence& sequence) {
    std::vector<std::uint8_t> background(surface_bytes);
    for (std::size_t index = 0U; index + 3U < background.size(); index += 4U) {
        const std::uint32_t word = premultiplied_random(sequence);
        std::memcpy(background.data() + index, &word, 4U);
    }
    constexpr std::array<gradient::Shape, 4> shapes{gradient::Shape::linear, gradient::Shape::radial,
                                                     gradient::Shape::focal, gradient::Shape::conic};
    for (const gradient::Shape shape : shapes) {
        for (std::size_t index = 0U; index < cases_per_shape; ++index) {
            const Made made = make_case(sequence, shape);
            const std::optional<blit::BlitClip> clip = make_clip(sequence);
            if (!clip) continue;
            for (const bool opaque : {false, true}) {
                std::vector<std::uint8_t> drawn = background;
                std::vector<std::uint8_t> expected = background;
                const blit::BlitTarget target{drawn.data(), surface_row_bytes, surface_width, surface_height, opaque};
                const blit::BlitTarget reference{expected.data(), surface_row_bytes, surface_width, surface_height, opaque};
                const blit::BlitStatus status =
                    gradient::fill_gradient(target, *clip, std::span<const gradient::GradientRow>(&made.row, 1U));
                fill_reference(reference, *clip, made.row);
                if (status != blit::BlitStatus::success || drawn != expected) {
                    std::size_t at = 0U;
                    while (at < drawn.size() && drawn[at] == expected[at]) ++at;
                    std::printf("gradient shape %d case %zu opaque %d: status %d, byte %zu is %u, reference %u\n",
                                static_cast<int>(shape), index, opaque ? 1 : 0, static_cast<int>(status), at,
                                at < drawn.size() ? drawn[at] : 0U, at < expected.size() ? expected[at] : 0U);
                    return false;
                }
            }
        }
    }
    return true;
}

bool near(const double a, const double b, const double tolerance) { return std::abs(a - b) <= tolerance; }

// A partial final chunk, unaligned rows, and distinct destination
// bytes catch accidental reuse of the blended result across rows.
bool check_repeated_rows(corpus::Sequence& sequence) {
    constexpr std::size_t stride = 259U * 4U + 7U;
    std::vector<std::uint8_t> drawn(stride * 5U);
    const blit::BlitClip clip = blit::clip_of_pixels(blit::PixelRect{1, 1, 258, 5});
    for (const gradient::Shape shape : {gradient::Shape::linear, gradient::Shape::radial,
                                        gradient::Shape::conic, gradient::Shape::focal}) {
        for (std::size_t index = 0U; index < 64U; ++index) {
            Made made = make_case(sequence, shape);
            made.row.area = blit::PixelRect{0, 0, 259, 5};
            made.row.coverage = {};
            made.row.field.ux = 0.0078125;
            made.row.field.uy = 0.0;
            if (shape != gradient::Shape::linear) made.row.field.vy = 0.0;
            for (std::uint8_t& byte : drawn) byte = static_cast<std::uint8_t>(sequence.next());
            std::vector<std::uint8_t> expected = drawn;
            const bool opaque = index % 2U == 0U;
            const blit::BlitTarget target{drawn.data(), stride, 259U, 5U, opaque};
            const blit::BlitTarget reference{expected.data(), stride, 259U, 5U, opaque};
            fill_reference(reference, clip, made.row);
            const blit::BlitStatus status =
                gradient::fill_gradient(target, clip, std::span<const gradient::GradientRow>(&made.row, 1U));
            if (status != blit::BlitStatus::success || drawn != expected) {
                std::printf("repeated gradient shape %d case %zu failed\n", static_cast<int>(shape), index);
                return false;
            }
        }
    }
    return true;
}

bool check_places() {
    gradient::Field field{};
    field.shape = gradient::Shape::linear;
    bool good = near(gradient::field_position(field, 0.25, 9.0), 0.25, 1e-12);
    field.shape = gradient::Shape::radial;
    good = good && near(gradient::field_position(field, 0.6, 0.8), 1.0, 1e-12) &&
           near(gradient::field_position(field, 0.0, 0.0), 0.0, 1e-12);
    field.shape = gradient::Shape::focal;
    field.focus_u = 0.5;
    field.focus_v = -0.25;
    // The focus is t = 0; every point of the unit circle t = 1; with no
    // focus the focal field is the radial one.
    good = good && near(gradient::field_position(field, 0.5, -0.25), 0.0, 1e-12) &&
           near(gradient::field_position(field, 0.0, 1.0), 1.0, 1e-12) &&
           near(gradient::field_position(field, -0.8, 0.6), 1.0, 1e-12);
    field.focus_u = 0.0;
    field.focus_v = 0.0;
    good = good && near(gradient::field_position(field, 0.3, 0.4), 0.5, 1e-12);
    // A focal circle (SVG 2's fr): every point's t puts it on the circle of
    // radius r0 + t (1 - r0) about (1 - t) F, over a grid of points and
    // several circles; its rim is t = 0 and the unit circle t = 1.
    const double circles[][3] = {{0.0, 0.0, 0.25}, {0.4, -0.2, 0.3}, {-0.1, 0.6, 0.1}, {0.0, 0.5, 0.0}};
    for (const double* circle : circles) {
        field.focus_u = circle[0];
        field.focus_v = circle[1];
        field.focus_radius = circle[2];
        good = good && near(gradient::field_position(field, circle[0] + circle[2], circle[1]), 0.0, 1e-9) &&
               near(gradient::field_position(field, 0.6, -0.8), 1.0, 1e-9);
        for (int row = -12; row <= 12; ++row) {
            for (int column = -12; column <= 12; ++column) {
                const double u = column / 8.0;
                const double v = row / 8.0;
                const double t = gradient::field_position(field, u, v);
                const double radius = circle[2] + t * (1.0 - circle[2]);
                const double cu = (1.0 - t) * circle[0];
                const double cv = (1.0 - t) * circle[1];
                const double distance = std::sqrt((u - cu) * (u - cu) + (v - cv) * (v - cv));
                good = good && radius >= -1e-9 && near(distance, radius, 1e-9);
            }
        }
    }
    field.focus_u = 0.0;
    field.focus_v = 0.0;
    field.focus_radius = 0.0;
    field.shape = gradient::Shape::conic;
    // The quarter turns from +u towards +v, within the sweep polynomial's
    // error (largest at the octant's edge, 2.7e-5 of a turn at 1/8).
    good = good && near(gradient::field_position(field, 1.0, 0.0), 0.0, 5e-5) &&
           near(gradient::field_position(field, 0.0, 1.0), 0.25, 5e-5) &&
           near(gradient::field_position(field, -1.0, 0.0), 0.5, 5e-5) &&
           near(gradient::field_position(field, 0.0, -1.0), 0.75, 5e-5) &&
           near(gradient::field_position(field, 1.0, 1.0), 0.125, 5e-5);
    // Just below +u the turn wraps: within [0, 1), at its end or its start.
    const double wrapped = gradient::field_position(field, 1.0, -1e-9);
    good = good && wrapped >= 0.0 && wrapped < 1.0 && (wrapped < 1e-5 || wrapped > 1.0 - 1e-5);
    if (!good) {
        std::printf("gradient: a field place is wrong (conic %.9g %.9g %.9g)\n", gradient::field_position(field, 0.0, 1.0),
                    gradient::field_position(field, 1.0, 1.0), wrapped);
    }
    return good;
}

// Whether fill_gradient refuses `rows` whole, leaving `pixels` as `untouched`.
bool refused_whole(const blit::BlitTarget& target, const blit::BlitClip& clip,
                   const std::span<const gradient::GradientRow> rows, const std::vector<std::uint8_t>& pixels,
                   const std::vector<std::uint8_t>& untouched, const char* const what) {
    if (gradient::fill_gradient(target, clip, rows) == blit::BlitStatus::invalid_geometry && pixels == untouched) {
        return true;
    }
    std::printf("gradient: %s was not refused whole\n", what);
    return false;
}

bool check_refusals() {
    std::vector<std::uint8_t> pixels(surface_bytes, 0x5AU);
    const std::vector<std::uint8_t> untouched = pixels;
    const blit::BlitTarget target{pixels.data(), surface_row_bytes, surface_width, surface_height, false};
    const blit::BlitClip clip = blit::clip_of_pixels(blit::PixelRect{0, 0, surface_width, surface_height});
    const std::array<float, 2> offsets{0.0F, 1.0F};
    const std::array<float, 2> backwards{0.75F, 0.25F};
    std::vector<std::uint32_t> samples(gradient::ramp_sample_count(2U), 0xFF336699U);
    gradient::GradientRow good{};
    good.ramp = gradient::Ramp{offsets, samples};
    good.area = blit::PixelRect{0, 0, 8, 8};
    std::array<gradient::GradientRow, 2> rows{good, good};
    bool refused = true;
    rows[1].ramp.offsets = backwards;
    refused = refused_whole(target, clip, rows, pixels, untouched, "offsets out of order") && refused;
    rows[1] = good;
    rows[1].ramp.samples = std::span<const std::uint32_t>(samples.data(), samples.size() - 1U);
    refused = refused_whole(target, clip, rows, pixels, untouched, "a sample short") && refused;
    rows[1] = good;
    rows[1].ramp = gradient::Ramp{};
    refused = refused_whole(target, clip, rows, pixels, untouched, "an empty ramp") && refused;
    rows[1] = good;
    rows[1].field.shape = gradient::Shape::focal;
    rows[1].field.focus_u = 1.0;
    refused = refused_whole(target, clip, rows, pixels, untouched, "a focus on the circle") && refused;
    rows[1] = good;
    rows[1].field.u0 = std::nan("");
    refused = refused_whole(target, clip, rows, pixels, untouched, "a field not finite") && refused;
    rows[1] = good;
    rows[1].area = blit::PixelRect{0, 0, surface_width + 1, 8};
    refused = refused_whole(target, clip, rows, pixels, untouched, "an area past the target") && refused;
    rows[1] = good;
    rows[1].coverage = blit::CoverageSource{std::span<const std::uint8_t>(untouched.data(), 10U), 8U, 8U, 8U, 0, 0};
    refused = refused_whole(target, clip, rows, pixels, untouched, "coverage that does not hold its rows") && refused;
    rows[1] = good;
    rows[1].coverage = blit::CoverageSource{untouched, 8U, 2U, std::numeric_limits<std::size_t>::max(), 0, 0};
    refused = refused_whole(target, clip, rows, pixels, untouched, "a wrapping stride") && refused;
    rows[1].coverage.row_bytes = 8U;
    rows[1].coverage.left = std::numeric_limits<std::int64_t>::max();
    refused = refused_whole(target, clip, rows, pixels, untouched, "a wrapping right edge") && refused;
    return refused;
}

} // namespace

int main() {
    corpus::Sequence sequence;
    const bool passed = check_places() && check_refusals() && check_fills(sequence) && check_repeated_rows(sequence);
    if (!passed) return 1;
    std::puts("gradients: every case matches its reference, every refusal leaves the target");
    return 0;
}
