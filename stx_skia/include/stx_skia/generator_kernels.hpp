#pragma once
// Generators: coverage and pixels made from geometry, into scratch the caller
// owns.
//
// These kernels are Generation's drawing half (DRAWING_PLAN.md, sub-plan 6):
// coverage of a rounded rectangle, a stroke, a line and a path; gradient ramps
// (linear, radial, conic and focal, with spread); blur; glyph coverage. Each
// writes 8-bit coverage or premultiplied BGRA8 pixels for one device area
// into a scratch object, and a blitter (blit_kernels.hpp) puts the result on
// the raster. Like the drawing kernels (draw_kernels.hpp) they enter below the
// canvas: shapes are scan converted by the same SkScan calls the draw core
// makes, into a blitter that keeps the coverage instead of blending a colour.
//
// Scratch: a CoverageScratch, PixelScratch or BlurScratch is reserved once
// (the only allocation) and reused. A generator refuses with
// scratch_too_small, writing nothing, when its area or path exceeds what was
// reserved; the caller reserves more and calls again. What a generator wrote
// is read through the scratch's view() until the scratch is next written.
//
// Threads: a generator reads its arguments and writes only its scratch.
// Several threads may run generators at once, each with its own scratch, on
// shared const geometry and prepared objects. The scan converter's own edge
// storage (SkEdgeBuilder) starts on the stack and takes heap memory only for
// paths with more edges than fit there; that allocation is Skia's, inside the
// call, and is released before it returns.

#include "stx_skia/blit_kernels.hpp"
#include "stx_skia/draw_kernels.hpp"

#include "include/core/SkColor.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPath.h"
#include "include/core/SkPathTypes.h"
#include "include/core/SkPoint.h"
#include "include/core/SkRRect.h"
#include "include/core/SkRect.h"
#include "include/core/SkSpan.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace stx_skia::kernels {

// What a generator did.
enum class GeneratorStatus : std::uint8_t {
    // The scratch's view holds the result.
    written,
    // Nothing reaches the area (the view is empty).
    nothing,
    // The area, path or result is larger than the scratch was reserved for;
    // nothing written.
    scratch_too_small,
    // Geometry that is not finite, an empty or inverted spread, a map that
    // cannot be inverted, a prepared object not prepared; nothing written.
    invalid,
};

// 8-bit coverage a generator wrote: `width` x `height` bytes, `row_bytes`
// apart, its top-left pixel at (left, top) in device pixels. Borrowed from
// the scratch until the scratch is next written or destroyed.
struct CoverageView final {
    std::span<const std::uint8_t> pixels{};
    std::size_t row_bytes{};
    std::int32_t width{};
    std::int32_t height{};
    std::int32_t left{};
    std::int32_t top{};
    // The runs the generator filled whole (coverage 255), by row and then
    // column, disjoint, as blend_coverage takes them (CoverageRow::full): a
    // subset, possibly empty, of the bytes that are 255.
    std::span<const blit::CoverageSpan> full{};
    // For a generation for the blend (CoverageUse::blend), one entry per
    // row: the bytes written (CoverageRow::extents); empty otherwise.
    std::span<const blit::CoverageRowExtent> extents{};
};

// How a generation's coverage will be read. plane: every byte, by any
// reader (the default). blend: only by blit::blend_coverage, given the
// view's runs and extents (CoverageRow::full, CoverageRow::extents): the
// generator then writes no whole run's bytes and clears nothing outside
// what it reaches, and the bytes outside each row's extent and inside its
// runs are left as they were. Bytes the blend reads are the plane's.
enum class CoverageUse : std::uint8_t { plane, blend };

// Premultiplied BGRA8 pixels a generator wrote, borrowed as CoverageView.
struct PixelView final {
    std::span<const std::uint8_t> pixels{};
    std::size_t row_bytes{};
    std::int32_t width{};
    std::int32_t height{};
    std::int32_t left{};
    std::int32_t top{};
};

// The views as the blitters take them.
[[nodiscard]] blit::CoverageSource coverage_source(const CoverageView& view) noexcept;
[[nodiscard]] blit::PixelSource pixel_source(const PixelView& view) noexcept;

// The largest side a generator's area may have (the canvas's untiled limit).
inline constexpr std::int32_t maximum_generator_side = 8191;

class CoverageScratch final {
public:
    CoverageScratch() = default;
    ~CoverageScratch() = default;
    CoverageScratch(const CoverageScratch&) = delete;
    CoverageScratch& operator=(const CoverageScratch&) = delete;
    CoverageScratch(CoverageScratch&& other) noexcept = default;
    CoverageScratch& operator=(CoverageScratch&& other) noexcept = default;

    // Room for coverage of up to `area_pixels` pixels (width times height of
    // an area) and for paths of up to `points` points. Sizes only grow; a
    // reservation below the current one keeps it. Allocates (the generators'
    // only allocation) and forgets the last view.
    void reserve(std::size_t area_pixels, std::size_t points);
    [[nodiscard]] std::size_t area_capacity() const noexcept;
    [[nodiscard]] std::size_t point_capacity() const noexcept;
    // The coverage last written; empty before the first write and after a
    // generator found nothing.
    [[nodiscard]] CoverageView view() const& noexcept;
    CoverageView view() const&& = delete;

private:
    friend class GeneratorAccess;
    std::vector<std::uint8_t> coverage_;
    std::vector<SkPoint> points_;
    // The whole runs recorded since the view was set: a fixed capacity
    // reserved with the coverage; runs past it are not recorded.
    std::vector<blit::CoverageSpan> spans_;
    std::size_t span_count_{};
    // A blend generation's row extents (CoverageUse::blend), one per row of
    // the largest area, reserved with the coverage; `tracked_` while the
    // view's generation was one.
    std::vector<blit::CoverageRowExtent> extents_;
    bool tracked_{};
    CoverageView view_{};
};

class PixelScratch final {
public:
    PixelScratch() = default;
    ~PixelScratch() = default;
    PixelScratch(const PixelScratch&) = delete;
    PixelScratch& operator=(const PixelScratch&) = delete;
    PixelScratch(PixelScratch&& other) noexcept = default;
    PixelScratch& operator=(PixelScratch&& other) noexcept = default;

    // Room for pixels of up to `area_pixels` pixels. Allocates.
    void reserve(std::size_t area_pixels);
    [[nodiscard]] std::size_t area_capacity() const noexcept;
    [[nodiscard]] PixelView view() const& noexcept;
    PixelView view() const&& = delete;

private:
    friend class GeneratorAccess;
    std::vector<std::uint8_t> pixels_;
    PixelView view_{};
};

// ---------------------------------------------------------------------------
// Shape coverage: what SkScan writes for the shape under `map`, clipped to the
// device rectangle `area` (and to nothing else). Edges::antialiased is the
// supersampling or analytic scan converter the draw core picks
// (SkScan::AntiFillPath), Edges::hard the pixels whose centres the shape
// contains (SkScan::FillPath). A pixel the converter reaches twice keeps
// c + p * (255 - c) / 255.

// A rounded rectangle (its four elliptical radii), with no path built.
GeneratorStatus rrect_coverage(const DeviceMap& map, const SkRRect& rrect, Edges edges, const SkIRect& area,
                               CoverageScratch& scratch, CoverageUse use = CoverageUse::plane);

// The rows rrect_coverage fills whole for `rrect` under `map`, antialiased:
// where its device bounds lie on whole pixels, the rows clear of every
// corner, 255 across [left, right) and 0 beside; none otherwise, or when no
// row is clear. A caller may blend those rows as one colour
// (blit::blend_colour) and make coverage only for the rows above and below:
// rrect_coverage writes those rows' same bytes over an area cut to them.
[[nodiscard]] std::optional<blit::PixelRect> rrect_whole_rows(const DeviceMap& map, const SkRRect& rrect) noexcept;

// The ring between `outer` and `inner` (SkCanvas::drawDRRect's even-odd pair),
// antialiased; `inner` must lie inside `outer`. The pair's device outline is
// admitted as a DevicePath before it is scan converted, so a ring the map
// sends past device_coordinate_limit is refused (invalid).
GeneratorStatus drrect_coverage(const DeviceMap& map, const SkRRect& outer, const SkRRect& inner, const SkIRect& area,
                                CoverageScratch& scratch, CoverageUse use = CoverageUse::plane);

// The stroke of a rounded rectangle `width` wide, centred on its edge, with
// the default miter join: the ring between the rounded rectangle outset by
// half the width (radii grown) and inset by half the width (radii shrunk, held
// at zero), antialiased. Where the inset is empty the whole outset is filled.
GeneratorStatus stroke_rrect_coverage(const DeviceMap& map, const SkRRect& rrect, float width, const SkIRect& area,
                                      CoverageScratch& scratch);

// A line from `from` to `to`, `width` wide in its own coordinates, with `cap`
// (butt, round or square), antialiased; a width of 0 is the device hairline
// (SkScan::AntiHairLine). The outline is the one the canvas fills for a
// stroked drawLine: Skia's stroker (skpathutils::FillPathWithPaint at the
// map's resolution scale), mapped, its convexity found from its device
// points. A butt line of no length covers nothing; a map that sends a point
// past float's range is refused.
GeneratorStatus line_coverage(const DeviceMap& map, SkPoint from, SkPoint to, float width, SkPaint::Cap cap,
                              const SkIRect& area, CoverageScratch& scratch);

// How far from the origin a device coordinate the scan converters take may
// lie: the polygon blitters' and the clip mask's limit. Past it the
// converters' fixed-point steps (SkFDot6, 16.16) lose the coordinate or turn
// a non-number into an arbitrary column, so a device outline holding such a
// point is refused rather than converted.
inline constexpr double device_coordinate_limit = blit::polygon_coordinate_limit;

// A path in device pixels the converters may take: every point finite and
// within device_coordinate_limit, its bounds those of its points, its
// convexity the device direction's. Only device_path (and the generators'
// own shapes, through the same test) make one, so a converter's parameter
// is the proof. Borrows the scratch's point storage and the source path's
// verbs and weights: valid until the scratch is next reserved or the source
// path changes or goes. A default DevicePath is empty and covers nothing.
class DevicePath final {
public:
    DevicePath() = default;

    [[nodiscard]] std::size_t point_count() const noexcept;
    [[nodiscard]] SkRect bounds() const noexcept;
    [[nodiscard]] bool empty() const noexcept;

private:
    friend class GeneratorAccess;
    SkSpan<const SkPoint> points_{};
    SkSpan<const SkPathVerb> verbs_{};
    SkSpan<const float> conics_{};
    SkRect bounds_{SkRect::MakeEmpty()};
    SkPathFillType fill_type_{SkPathFillType::kWinding};
    SkPathConvexity convexity_{};
    std::uint8_t segment_masks_{};
};

// What device_path made: `path` is meaningful when `status` is written.
// scratch_too_small: the path has more points than the scratch's point
// capacity; invalid: the map or a source point is not finite, a device
// point lies beyond device_coordinate_limit, or the path cannot be read.
struct MappedPath final {
    GeneratorStatus status{GeneratorStatus::invalid};
    DevicePath path{};
};

// `path` under `map`, its points mapped into the scratch (point capacity),
// so no path is made per call. The path is the caller's, built once and
// kept; a temporary is refused at compile time because the result borrows
// its verbs.
[[nodiscard]] MappedPath device_path(const DeviceMap& map, const SkPath& path, CoverageScratch& scratch);
MappedPath device_path(const DeviceMap& map, const SkPath&& path, CoverageScratch& scratch) = delete;

// A filled device path, its fill type deciding the rule.
GeneratorStatus path_coverage(const DevicePath& path, Edges edges, const SkIRect& area, CoverageScratch& scratch,
                              CoverageUse use = CoverageUse::plane);

// The outline of a stroked path (joins, caps, dashes), made once: the fill
// path skpathutils::FillPathWithPaint makes of `path` under the stroke's
// paint at `resolution_scale` (the device scale the curves are flattened
// for, as the draw core passes it).
class PreparedStrokeOutline final {
public:
    PreparedStrokeOutline() = default;
    ~PreparedStrokeOutline() = default;
    PreparedStrokeOutline(const PreparedStrokeOutline&) = delete;
    PreparedStrokeOutline& operator=(const PreparedStrokeOutline&) = delete;
    PreparedStrokeOutline(PreparedStrokeOutline&& other) noexcept = default;
    PreparedStrokeOutline& operator=(PreparedStrokeOutline&& other) noexcept = default;

    // False (unprepared) when the stroke is not prepared, the scale is not
    // finite and positive, or stx_skia makes no outline.
    bool prepare(const SkPath& path, const PreparedStroke& stroke, float resolution_scale);
    [[nodiscard]] bool prepared() const noexcept;
    [[nodiscard]] const SkPath& outline() const& noexcept;
    const SkPath& outline() const&& = delete;

private:
    SkPath outline_{};
    bool prepared_{};
};

// The prepared outline under `map`, as device_path maps a path; invalid
// when the stroke is not prepared.
[[nodiscard]] MappedPath device_path(const DeviceMap& map, const PreparedStrokeOutline& stroke,
                                     CoverageScratch& scratch);
MappedPath device_path(const DeviceMap& map, const PreparedStrokeOutline&& stroke, CoverageScratch& scratch) = delete;

// The stroke's coverage: path_coverage of the outline device_path mapped
// from a PreparedStrokeOutline, antialiased.
GeneratorStatus stroke_coverage(const DevicePath& outline, const SkIRect& area, CoverageScratch& scratch);

// ---------------------------------------------------------------------------
// Gradient ramps.

// How a ramp continues past its ends: held at the end colours, repeated,
// reflected, or transparent (decal).
enum class GradientSpread : std::uint8_t { pad, repeat, reflect, decal };

// Entries in a prepared ramp: a position t in [0, 1] takes entry
// round(t * (ramp_entries - 1)).
inline constexpr std::size_t ramp_entries = 256U;

// The colours along a ramp, made once: each entry the stops' unpremultiplied
// colours interpolated linearly at its position, then premultiplied and
// rounded, as a BGRA8 word (blitters' premultiplied_word layout).
class PreparedRamp final {
public:
    // False (unprepared) when there is no colour, `offsets` is neither empty
    // (evenly spaced) nor one per colour, or an offset is not finite or
    // decreases. Offsets are held to [0, 1].
    bool prepare(SkSpan<const SkColor> colours, SkSpan<const float> offsets, GradientSpread spread);
    [[nodiscard]] bool prepared() const noexcept;
    [[nodiscard]] GradientSpread spread() const noexcept;
    [[nodiscard]] const std::array<std::uint32_t, ramp_entries>& table() const& noexcept;
    const std::array<std::uint32_t, ramp_entries>& table() const&& = delete;

private:
    std::array<std::uint32_t, ramp_entries> table_{};
    GradientSpread spread_{GradientSpread::pad};
    bool prepared_{};
};

// The position t of a point, in the gradient's own coordinates:
// - linear: the projection onto `from` -> `to`, 0 at `from`, 1 at `to`;
// - radial: the distance from `centre` over `radius`;
// - conic: the angle about `centre`, clockwise from +x on the y-down surface,
//   in degrees from `start_degrees`, over (end_degrees - start_degrees);
// - focal: the largest t for which the point lies on the circle centred at
//   focal + t * (centre - focal) of radius focal_radius + t * (radius -
//   focal_radius), that radius not negative (a two-point conical gradient
//   from the circle of focal_radius about `focal`, the point itself when
//   focal_radius is 0, to the circle of radius about `centre`; SVG 2's fr);
//   a point on no such circle is transparent whatever the spread.
struct LinearGradient final {
    SkPoint from{};
    SkPoint to{};
};
struct RadialGradient final {
    SkPoint centre{};
    float radius{};
};
struct ConicGradient final {
    SkPoint centre{};
    float start_degrees{};
    float end_degrees{360.0F};
};
struct FocalGradient final {
    SkPoint focal{};
    SkPoint centre{};
    float radius{};
    float focal_radius{};
};
using GradientGeometry = std::variant<LinearGradient, RadialGradient, ConicGradient, FocalGradient>;

// The ramp's pixels over `area`: each device pixel's centre mapped back by
// `map` into the gradient's coordinates, its t spread and looked up. Invalid
// for a degenerate geometry (no length, no radius, no angle, a map that does
// not scale both axes) or an unprepared ramp.
GeneratorStatus gradient_pixels(const DeviceMap& map, const GradientGeometry& geometry, const PreparedRamp& ramp,
                                const SkIRect& area, PixelScratch& scratch);

// A prepared shader's pixels over `area`, as SkCanvas::drawRect of the area
// with the shader's paint writes them onto transparent pixels (the drawing
// kernel fill_rect_shaded on the scratch). The draw core chooses its blitter
// in an arena that may take heap memory for some shaders; that allocation is
// Skia's and is released before the call returns.
GeneratorStatus shader_pixels(const DeviceMap& map, const PreparedShader& shader, const SkIRect& area,
                              PixelScratch& scratch);

// Multiplies the scratch's pixels by `coverage` at the same device pixels,
// each channel round(p * c / 255); pixels outside the coverage become
// transparent: a ramp limited to a shape. `coverage` must not be borrowed from
// `scratch`.
GeneratorStatus apply_coverage(PixelScratch& scratch, const CoverageView& coverage);

// ---------------------------------------------------------------------------
// Blur: the Gaussian of standard deviation sigma approximated by three box
// blurs (SVG's feGaussianBlur: box size d = floor(sigma * 3 * sqrt(2 * pi) / 4
// + 0.5); three boxes of d centred when d is odd; when even, two of d offset
// half a pixel each way and one of d + 1), horizontally then vertically, each
// box's mean rounded to a byte. Integer throughout once d is known.

class BlurScratch final {
public:
    BlurScratch() = default;
    ~BlurScratch() = default;
    BlurScratch(const BlurScratch&) = delete;
    BlurScratch& operator=(const BlurScratch&) = delete;
    BlurScratch(BlurScratch&& other) noexcept = default;
    BlurScratch& operator=(BlurScratch&& other) noexcept = default;

    // Room for results of up to `area_pixels` pixels whose longer side is at
    // most `longest_side` (the source's size plus blur_margin on each side).
    void reserve(std::size_t area_pixels, std::int32_t longest_side);
    [[nodiscard]] std::size_t area_capacity() const noexcept;
    [[nodiscard]] std::int32_t side_capacity() const noexcept;
    [[nodiscard]] CoverageView view() const& noexcept;
    CoverageView view() const&& = delete;

private:
    friend class GeneratorAccess;
    std::vector<std::uint8_t> result_;
    std::vector<std::uint8_t> line_;
    std::vector<std::uint8_t> spare_;
    std::vector<std::uint32_t> sums_;
    std::int32_t side_capacity_{};
    CoverageView view_{};
};

// The pixels a blur of `sigma` spreads coverage on each side; 0 when sigma
// gives no box (below about 0.27), nothing when sigma is not finite or above
// 1000.
[[nodiscard]] std::optional<std::int32_t> blur_margin(float sigma) noexcept;

// `source` blurred into the scratch: the result covers the source grown by
// blur_margin(sigma) on each side. `source` must not be borrowed from
// `scratch`.
GeneratorStatus blur_coverage(const CoverageView& source, float sigma, BlurScratch& scratch);

// ---------------------------------------------------------------------------
// Glyph coverage: a run's glyph masks, already rasterised (by STXlib's glyph
// face in GUI.Forms), placed and combined into one coverage, as GUI.Forms'
// glyph-run rasterizer combines its runs (glyph_run_raster.cpp): in order, a
// pixel that has p and gets c becomes c + p * (255 - c) / 255.

// One glyph's mask placed at whole device pixels: `width` x `height` bytes,
// `row_bytes` apart, its top-left at (left, top). Borrowed for the call.
struct GlyphMask final {
    std::span<const std::uint8_t> pixels{};
    std::size_t row_bytes{};
    std::int32_t width{};
    std::int32_t height{};
    std::int32_t left{};
    std::int32_t top{};
};

// A run's device origin: x keeps its subpixel phase in 1/64 pixel, the
// baseline y snapped to a whole pixel (GUI.Forms' glyph_run_origin).
struct GlyphOrigin final {
    std::int64_t pixel_x{};
    std::int64_t pixel_y{};
    std::int32_t phase_x{};
};
[[nodiscard]] GlyphOrigin glyph_origin(double device_x, double device_y) noexcept;

// The glyphs combined over the union of their masks, limited to `window`
// when given; a glyph wholly outside the window is left out and counted in
// `outside_glyphs` (set by every call). Invalid for a mask whose bytes do not
// hold its rows.
GeneratorStatus glyph_coverage(SkSpan<const GlyphMask> glyphs, const std::optional<SkIRect>& window,
                               CoverageScratch& scratch, std::uint32_t& outside_glyphs);

}  // namespace stx_skia::kernels
