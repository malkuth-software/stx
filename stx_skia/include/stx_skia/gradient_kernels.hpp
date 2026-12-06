#pragma once
// Gradient fills: a gradient shaded, covered and blended onto a raster in one
// pass, with no pixel plane between the steps.
//
// The kernel GUI.Forms' frame route calls for its gradient paint items
// (linear, radial circular and elliptical, focal and conic, each padded,
// repeated or reflected). It takes the gradient as two things the caller
// prepares once:
// - a Field: the affine map from a device pixel's centre into the gradient's
//   own space, where the shape is fixed (a unit line, a unit circle, a unit
//   circle with a focus, a turn about the origin);
// - a Ramp: the stops' offsets and, for each span between two neighbouring
//   stops, ramp_steps + 1 colours sampled evenly across it. The caller
//   computes the samples in linear light (GUI.Forms: interpolate_linear_light,
//   notes:build-notes/BLENDING_RULE.md section 3); the kernel interpolates
//   between neighbouring samples premultiplied, with 8-bit weights, which
//   stays within a tenth of a step of the linear-light colour.
//
// A pixel's t comes from its centre's place in the field (Shape), is spread
// (Spread) and looked up in the ramp; the colour is weighted by the row's
// coverage and the clip's, and blended source-over with blit_kernels.hpp's
// arithmetic (the shared composite, ADR-004):
//   s' = (s * w + 32640) / 65280, out = s' + (d * (255 - alpha') + 127) / 255,
// w the coverage (0..255) times the clip's (0..256). A wholly covered pixel
// of an opaque colour is stored.
//
// Validation, threads and allocation are as blit_kernels.hpp states: every
// row is checked before anything is written, nothing is allocated (a row's
// colours are made in a buffer on the stack), and calls on disjoint pixels
// may run at once.

#include "stx_skia/blit_kernels.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace stx_skia::gradient {

// Where in its field a pixel's t comes from, (u, v) the centre's place:
// - linear: t = u (the gradient's start at u = 0, its end at u = 1);
// - radial: t = sqrt(u^2 + v^2) (the ellipse mapped to the unit circle);
// - focal: the largest t for which (u, v) lies on the circle of radius
//   r0 + t * (1 - r0) centred at (1 - t) * F, F = (focus_u, focus_v) and
//   r0 = focus_radius with |F| + r0 < 1: the cone from the focal circle
//   (t = 0; the focus itself when r0 is 0) to the unit circle (t = 1), the
//   two-point conical gradient of SVG 2's fx, fy, fr and canvas's
//   createRadialGradient with the start circle inside the end circle.
//   Inside the focal circle t is negative (padded to the first stop);
// - conic: t = the angle of (u, v) from +u towards +v over a whole turn,
//   in [0, 1).
enum class Shape : std::uint8_t { linear, radial, focal, conic };

// How t continues past [0, 1]: held at the ends, repeated, or reflected.
enum class Spread : std::uint8_t { pad, repeat, reflect };

// The field: a device pixel (x, y) is shaded at its centre's place
//   u = ux * (x + 0.5) + uy * (y + 0.5) + u0,
//   v = vx * (x + 0.5) + vy * (y + 0.5) + v0.
struct Field final {
    Shape shape{Shape::linear};
    Spread spread{Spread::pad};
    double ux{1.0};
    double uy{0.0};
    double u0{0.0};
    double vx{0.0};
    double vy{1.0};
    double v0{0.0};
    // focal only: the focus and the focal circle's radius, in the unit
    // circle's units, |F| + focus_radius < 1 and focus_radius >= 0.
    double focus_u{0.0};
    double focus_v{0.0};
    double focus_radius{0.0};
};

// Intervals each span between two stops is sampled at.
inline constexpr std::uint32_t ramp_steps = 64U;
// The most stops a ramp may hold.
inline constexpr std::size_t maximum_stops = 64U;

// The samples a ramp of `stops` stops holds: one for a single stop, else
// ramp_steps + 1 per span.
[[nodiscard]] constexpr std::size_t ramp_sample_count(const std::size_t stops) noexcept {
    return stops < 2U ? stops : (stops - 1U) * (static_cast<std::size_t>(ramp_steps) + 1U);
}

// The stops' offsets, non-decreasing within [0, 1] (two equal offsets make a
// hard stop), and their samples, ramp_sample_count(offsets.size()) of them:
// span k's sample j (0..ramp_steps) is the colour j / ramp_steps of the way
// from stop k to stop k + 1, as a premultiplied BGRA8 word
// (blit::premultiplied_word's layout). Below the first offset t takes the
// first sample, above the last offset the last. Borrowed for the call.
struct Ramp final {
    std::span<const float> offsets{};
    std::span<const std::uint32_t> samples{};
};

// One gradient drawn: its field and ramp over `area` (device pixels within
// the target), weighted by `coverage` where its pixels are given (0 outside
// its bounds), or wholly covered where they are not.
struct GradientRow final {
    Field field{};
    Ramp ramp{};
    blit::PixelRect area{};
    blit::CoverageSource coverage{};
};

// Draws the rows in order. invalid_geometry, with nothing written, for an
// invalid target or clip, an area outside the target or beyond
// maximum_extent, a coverage whose bytes do not hold its rows, a ramp whose
// offsets are not finite, out of order or outside [0, 1], whose samples do
// not match its stops, or that has no stop or more than maximum_stops, a
// field whose numbers are not finite, or a focal circle (focus and radius)
// not inside the unit circle.
[[nodiscard]] blit::BlitStatus fill_gradient(const blit::BlitTarget& target, const blit::BlitClip& clip,
                                             std::span<const GradientRow> rows) noexcept;

// One pixel's t before it is spread, as fill_gradient computes it: exposed
// for tests and for callers that place a gradient's stops.
[[nodiscard]] double field_position(const Field& field, double u, double v) noexcept;

}  // namespace stx_skia::gradient
