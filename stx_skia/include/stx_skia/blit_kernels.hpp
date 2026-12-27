#pragma once
// Blitters: pixels and coverage already made, moved onto a raster.
//
// These kernels are Generation's straight-through half (DRAWING_PLAN.md,
// sub-plan 3): store a colour, copy rows, blend pixels, blend coverage with a
// colour, each in an unscaled, a scaled and a general-affine form, and blend a
// colour over whole pixels (coverage 255 throughout, no coverage read), each under
// a clip that is a rectangle, a rounded rectangle (nested once) or a shaped
// clip's coverage. They hold no state and know no canvas: every call states
// the raster, its rows of arguments and the clip. The arithmetic is GUI.Forms'
// shared composite (ADR-004, gui_forms src/core/text/composite at 8463af80f):
// integer throughout, so the same inputs give the same bytes on every machine.
//
// Vocabulary:
// - BlitTarget: the raster, premultiplied BGRA8 (blue, green, red, alpha in
//   memory), borrowed for the call. `opaque` marks a raster whose alpha is not
//   maintained (a GDI DIB): every pixel written gets alpha 255.
// - A row of arguments: one record per thing drawn. A call draws its rows in
//   order, so later rows land over earlier ones; one call draws a run of one
//   kind.
// - BlitClip: the clip in 1/256-pixel fixed point. A pixel's clip coverage is
//   0..256: the covered area of the pixel inside the rectangle, times each
//   rounded rectangle's corner coverage (from the pixel centre's distance to
//   the arc), times the shaped clip's coverage entry, each product rounded
//   once. Pixels of coverage 256 (the interior) take the 64-pixel block
//   kernels; the rest take the per-pixel path.
//
// Validation: every call checks the target, the clip and every row before it
// writes; a call that finds one invalid returns invalid_geometry and writes
// nothing. Rows of arguments and the clip's coverage must not overlap the
// target's pixels. No call allocates: each block kernel's scratch is on the
// stack.
//
// Threads: no kernel touches anything but its arguments. Several threads may
// run kernels on one target at once when the pixels their clips reach are
// disjoint.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace stx_skia::blit {

// One device pixel in the clip's fixed point.
inline constexpr std::int64_t fixed_unit = 256;
// The largest side of a target, a source or a coverage, in pixels.
inline constexpr std::uint32_t maximum_extent = 32768U;
// Coordinates beyond this many pixels from the origin are refused, so that no
// fixed-point product leaves 64-bit integers.
inline constexpr double coordinate_limit = 100'000'000.0;

// The raster drawn into: `width` x `height` pixels, `row_bytes` apart,
// premultiplied BGRA8. Borrowed.
struct BlitTarget final {
    std::uint8_t* pixels{};
    std::size_t row_bytes{};
    std::uint32_t width{};
    std::uint32_t height{};
    bool opaque{};
};

// Whether a call may write `target`: pixels present, both sides positive and
// at most maximum_extent, rows at least width * 4 bytes apart.
[[nodiscard]] bool valid_target(const BlitTarget& target) noexcept;

// Device pixels [left, right) x [top, bottom); empty when right <= left or
// bottom <= top.
struct PixelRect final {
    std::int64_t left{};
    std::int64_t top{};
    std::int64_t right{};
    std::int64_t bottom{};
};

// Device edges in 1/256 of a pixel.
struct FixedRect final {
    std::int64_t left{};
    std::int64_t top{};
    std::int64_t right{};
    std::int64_t bottom{};
};

// A shaped clip's coverage, borrowed: one entry per device pixel, 0..256 (an
// entry above 256 is read as 256), row-major with stride `width`, its top-left
// pixel at (left, top). A pixel outside it has coverage 0.
struct CoverageClipView final {
    std::span<const std::uint16_t> coverage{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::int64_t left{};
    std::int64_t top{};
};

// A rounded rectangle of the clip, prepared: its edges in fixed point and its
// radius in fixed point, held to half its shorter side.
struct RoundedArea final {
    FixedRect rect{};
    std::int64_t radius{};
};

// The prepared clip every blitter takes. `outer_rounded` is present only
// beside `rounded` (the rounded clip enclosing it, when rounded clips nest).
// Built by the factories below; a plain value, copied freely.
struct BlitClip final {
    FixedRect rect{};
    std::optional<RoundedArea> rounded{};
    std::optional<RoundedArea> outer_rounded{};
    std::optional<CoverageClipView> mask{};
};

// The clip of whole pixels `pixels`: no partial coverage anywhere.
[[nodiscard]] BlitClip clip_of_pixels(const PixelRect& pixels) noexcept;
// `pixels` under a shaped clip's coverage `mask`, which must hold at least
// width * height entries (checked by every blitter).
[[nodiscard]] BlitClip clip_of_coverage(const PixelRect& pixels, const CoverageClipView& mask) noexcept;

// A clip area in device pixels, edges at any fraction.
struct ClipArea final {
    double x{};
    double y{};
    double width{};
    double height{};
};

struct RoundedClipArea final {
    ClipArea area{};
    double radius{};
};

// A clip as GUI.Forms' painter holds it (TextCompositeClip): a rectangle, a
// rounded clip and the rounded clip enclosing it, and a shaped clip's
// coverage.
struct ClipShape final {
    ClipArea rect{};
    std::optional<RoundedClipArea> rounded{};
    // Read only beside `rounded`.
    std::optional<RoundedClipArea> outer_rounded{};
    std::optional<CoverageClipView> mask{};
};

// The prepared clip of `shape`: every edge rounded to 1/256 of a pixel, every
// radius held to half its rectangle's shorter side. Nothing (the blit is
// refused as invalid geometry) when an edge or radius is not finite or beyond
// coordinate_limit, a size or radius is negative, or the mask's entries are
// fewer than its size needs.
[[nodiscard]] std::optional<BlitClip> clip_of_shape(const ClipShape& shape) noexcept;

// The clip's coverage of device pixel (x, y), 0..256.
[[nodiscard]] std::uint32_t clip_coverage(const BlitClip& clip, std::int64_t x, std::int64_t y) noexcept;

// The pixels a mask covers: its top-left pixel and its size.
struct CoverageBounds final {
    std::int64_t left{};
    std::int64_t top{};
    std::uint32_t width{};
    std::uint32_t height{};
};

// A clip's coverage of every pixel of `bounds`, into `coverage` (bounds.width
// * bounds.height entries, row-major): the coverage a shaped clip is built
// with once, when its picture is written. False, with nothing written, when
// `coverage` is too small, a side exceeds maximum_extent, or the clip's own
// mask is too small for its size.
[[nodiscard]] bool write_clip_coverage(const BlitClip& clip, const CoverageBounds& bounds,
                                       std::span<std::uint16_t> coverage) noexcept;

// Multiplies `coverage` (the mask at `bounds`) by an enclosing mask's
// coverage at the same device pixels, (c * e + 128) / 256 per pixel, 0 where
// the enclosing mask does not reach: nested shaped clips. The two must not
// overlap. False, with nothing written, when either holds fewer entries than
// its bounds need.
[[nodiscard]] bool intersect_coverage(const CoverageBounds& enclosing_bounds, std::span<const std::uint16_t> enclosing,
                                      const CoverageBounds& bounds, std::span<std::uint16_t> coverage) noexcept;

// ---------------------------------------------------------------------------
// Path coverage for shaped clips: GUI.Forms' clip-mask rasterizer
// (clip_mask.cpp). Every vertex is rounded once to 1/256 of a pixel; after
// that the arithmetic is integer. Across a row, coverage is the exact covered
// length; down a pixel the inside is sampled on polygon_sub_rows rows at the
// centres of equal bands. A pixel's coverage is the rounded mean, 0..256.

inline constexpr std::int64_t polygon_sub_rows = 16;
// Vertices beyond this many pixels from the origin are refused.
inline constexpr double polygon_coordinate_limit = 4'000'000.0;

enum class FillRule : std::uint8_t { nonzero, even_odd };

struct PolygonPoint final {
    double x{};
    double y{};
};

// One edge in fixed point, top end first; winding +1 drawn downward, -1
// upward.
struct PolygonEdge final {
    std::int64_t top_x{};
    std::int64_t top_y{};
    std::int64_t bottom_x{};
    std::int64_t bottom_y{};
    std::int32_t winding{};
};

struct PolygonCrossing final {
    std::int64_t x{};
    std::int32_t winding{};
};

// The rasterizer's storage, owned by one execution context and reserved once:
// polygon_coverage never grows it, and refuses a polygon or a width beyond
// what was reserved.
class PolygonWorkspace final {
public:
    PolygonWorkspace() = default;
    ~PolygonWorkspace() = default;
    PolygonWorkspace(const PolygonWorkspace&) = delete;
    PolygonWorkspace& operator=(const PolygonWorkspace&) = delete;
    PolygonWorkspace(PolygonWorkspace&& other) noexcept = default;
    PolygonWorkspace& operator=(PolygonWorkspace&& other) noexcept = default;

    // Room for polygons of up to `points` vertices over masks up to `width`
    // pixels wide. Allocates (the only allocation); std::bad_alloc leaves the
    // capacities at least what they were.
    void reserve(std::size_t points, std::uint32_t width);
    [[nodiscard]] std::size_t point_capacity() const noexcept;
    [[nodiscard]] std::uint32_t width_capacity() const noexcept;

private:
    friend class PolygonWorkspaceAccess;
    std::vector<PolygonEdge> edges_;
    // Indices into edges_ of the edges that reach the current row.
    std::vector<std::size_t> active_;
    std::vector<PolygonCrossing> crossings_;
    // Per pixel of one row, summed over its sample rows: the covered length
    // of pixels a span ends in (width + 1 entries), and the change in the
    // count of wholly covered pixels at each pixel.
    std::vector<std::int32_t> partial_;
    std::vector<std::int32_t> whole_changes_;
    std::size_t point_capacity_{};
    std::uint32_t width_capacity_{};
};

enum class PolygonStatus : std::uint8_t {
    success,
    // A contour end that does not fit the points, a mask larger than
    // maximum_extent or than `coverage`, or a vertex that is not finite.
    invalid_geometry,
    // A vertex or a mask edge beyond polygon_coordinate_limit.
    out_of_range,
    // More vertices or a wider mask than the workspace was reserved for.
    workspace_too_small,
};

// Fills `coverage` (bounds.width * bounds.height entries, row-major) with the
// coverage of the device-space polylines `points`, contour i ending at
// contour_ends[i] (exclusive, non-decreasing), filled by `rule`. An open
// contour is closed by a straight edge. Validates everything before writing;
// on failure `coverage` is unchanged.
[[nodiscard]] PolygonStatus polygon_coverage(std::span<const PolygonPoint> points,
                                             std::span<const std::size_t> contour_ends, FillRule rule,
                                             const CoverageBounds& bounds, PolygonWorkspace& workspace,
                                             std::span<std::uint16_t> coverage) noexcept;

// ---------------------------------------------------------------------------
// The rows of arguments and the blitters.

enum class BlitStatus : std::uint8_t { success, invalid_geometry };

// How a weighted source pixel joins the target pixel (GUI.Forms'
// PartCompositeBlend, every formula integer and rounded once as stated
// there): premultiplied source-over; plus (added, clamped at 255); copy (the
// target replaced in proportion to the weight, transparent source included);
// and the separable modes of Compositing and Blending Level 1.
enum class Blend : std::uint8_t {
    source_over,
    plus,
    multiply,
    screen,
    copy,
    overlay,
    darken,
    lighten,
    color_dodge,
    color_burn,
    hard_light,
    soft_light,
    difference,
    exclusion,
};

// Premultiplied BGRA8 pixels, borrowed: `width` x `height`, `row_bytes`
// apart.
struct PixelSource final {
    std::span<const std::uint8_t> pixels{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_bytes{};
};

// 8-bit coverage, borrowed: `width` x `height`, `row_bytes` apart, its
// top-left pixel at (left, top) in device pixels.
struct CoverageSource final {
    std::span<const std::uint8_t> pixels{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_bytes{};
    std::int64_t left{};
    std::int64_t top{};
};

// An unpremultiplied colour.
struct StraightColour final {
    std::uint8_t red{};
    std::uint8_t green{};
    std::uint8_t blue{};
    std::uint8_t alpha{};
};

// A premultiplied BGRA8 pixel as the little-endian word blitters store:
// blue in the low byte, alpha in the high byte.
[[nodiscard]] std::uint32_t premultiplied_word(const StraightColour& colour) noexcept;

// ---- store: a colour that replaces --------------------------------------
//
// Each pixel of the row's rectangle the clip covers whole becomes `pixel`; a
// pixel the clip covers in part c (0..256) is copied in proportion, each
// channel (p * w + 32640) / 65280 + (d * (65280 - w) + 32640) / 65280 with
// w = 255 * c, clamped at 255 (Blend::copy at full opacity). An opaque target
// gets alpha 255.

struct StoreRow final {
    PixelRect rect{};
    std::uint32_t pixel{};
};
[[nodiscard]] BlitStatus store(const BlitTarget& target, const BlitClip& clip, std::span<const StoreRow> rows) noexcept;

// Scaled: the rectangle's edges at any 1/256 of a pixel (a rectangle under a
// scale and translation, mapped by the caller). A pixel's weight is its
// covered area times the clip's coverage, each product rounded once.
struct ScaledStoreRow final {
    FixedRect rect{};
    std::uint32_t pixel{};
};
[[nodiscard]] BlitStatus store_scaled(const BlitTarget& target, const BlitClip& clip,
                                      std::span<const ScaledStoreRow> rows) noexcept;

// device x = xx * x + xy * y + tx, device y = yx * x + yy * y + ty.
struct AffineMap final {
    double xx{1.0};
    double xy{0.0};
    double tx{0.0};
    double yx{0.0};
    double yy{1.0};
    double ty{0.0};
};

// General affine: the rectangle (x, y, width, height) in its own coordinates
// under `map`. A pixel's coverage across each pair of opposite edges is half
// a pixel plus the signed distance from its centre to the nearer edge of the
// pair, held to [0, 1] and rounded to 1/256; the two pairs' coverages
// multiply. For an axis-aligned map this is the covered area store_scaled
// takes. A map whose determinant is 0 or not finite is refused.
struct AffineStoreRow final {
    ClipArea rect{};
    AffineMap map{};
    std::uint32_t pixel{};
};
[[nodiscard]] BlitStatus store_affine(const BlitTarget& target, const BlitClip& clip,
                                      std::span<const AffineStoreRow> rows) noexcept;

// ---- copy rows: solid pixels that replace --------------------------------
//
// Source-over of a solid source (every alpha 255) at full opacity: where the
// clip covers whole, the source's rows are copied; where in part, blended
// source-over at the clip's weight. A source not wholly solid must be drawn
// with blend_pixels: its rows would be copied, not blended.

struct CopyRow final {
    PixelSource source{};
    std::int64_t left{};
    std::int64_t top{};
};
[[nodiscard]] BlitStatus copy_rows(const BlitTarget& target, const BlitClip& clip, std::span<const CopyRow> rows) noexcept;

// ---- blend pixels ---------------------------------------------------------
//
// The source placed at (left, top), one source pixel per device pixel, joined
// by `blend` at weight opacity (0..255) times clip coverage (0..256). With w
// that weight and s a source channel, source-over writes
//   s' = (s * w + 32640) / 65280, out = s' + (d * (255 - alpha') + 127) / 255.
// `solid` says every source alpha is 255 (source-over at full opacity then
// copies the interior); `solid_interior`, in source pixels, says those
// pixels' alphas are 255 (copied where the clip covers them whole); empty
// when right <= left. Anything not proved solid must stay outside both.

struct PixelsRow final {
    PixelSource source{};
    std::int64_t left{};
    std::int64_t top{};
    std::uint8_t opacity{255U};
    Blend blend{Blend::source_over};
    bool solid{};
    PixelRect solid_interior{};
};
[[nodiscard]] BlitStatus blend_pixels(const BlitTarget& target, const BlitClip& clip,
                                      std::span<const PixelsRow> rows) noexcept;

// Scaled: the source shown across `shown_width` x `shown_height` device pixels
// from (left, top) (zero for the source's own size). Each device pixel's
// centre is mapped onto the source and sampled bilinearly in premultiplied
// colour with 8-bit weights, transparent beyond the source's edges.
struct ScaledPixelsRow final {
    PixelSource source{};
    std::int64_t left{};
    std::int64_t top{};
    std::uint32_t shown_width{};
    std::uint32_t shown_height{};
    std::uint8_t opacity{255U};
    Blend blend{Blend::source_over};
};
[[nodiscard]] BlitStatus blend_pixels_scaled(const BlitTarget& target, const BlitClip& clip,
                                             std::span<const ScaledPixelsRow> rows) noexcept;

// General affine: `map` takes source pixel coordinates to device pixels. Each
// device pixel whose centre the map takes back inside the source is sampled
// there as the scaled form samples (transparent texels beyond the edges); the
// per-pixel path throughout. For a scale and whole-pixel translation whose
// arithmetic is exact this is the scaled form. A map whose determinant is 0
// or not finite is refused.
struct AffinePixelsRow final {
    PixelSource source{};
    AffineMap map{};
    std::uint8_t opacity{255U};
    Blend blend{Blend::source_over};
};
[[nodiscard]] BlitStatus blend_pixels_affine(const BlitTarget& target, const BlitClip& clip,
                                             std::span<const AffinePixelsRow> rows) noexcept;

// Copy rows scaled and under a general affine map: blend_pixels_scaled and
// blend_pixels_affine with source-over at full opacity. Where the samples of
// a solid source lie wholly inside it they are solid, and the block kernels
// copy them; at the source's edges they blend toward transparent.
struct ScaledCopyRow final {
    PixelSource source{};
    std::int64_t left{};
    std::int64_t top{};
    std::uint32_t shown_width{};
    std::uint32_t shown_height{};
};
[[nodiscard]] BlitStatus copy_rows_scaled(const BlitTarget& target, const BlitClip& clip,
                                          std::span<const ScaledCopyRow> rows) noexcept;
struct AffineCopyRow final {
    PixelSource source{};
    AffineMap map{};
};
[[nodiscard]] BlitStatus copy_rows_affine(const BlitTarget& target, const BlitClip& clip,
                                          std::span<const AffineCopyRow> rows) noexcept;

// ---- blend coverage with a colour ----------------------------------------
//
// source_over blends the colour (its alpha included) over the target with
// alpha = coverage * colour alpha * clip, rounded once, each channel rounded
// once: out = (c * alpha + d * (255 - alpha) + 127) / 255. source replaces the
// target with the premultiplied colour, alpha included, in proportion to
// coverage times clip. The two agree for opaque colours.

enum class CoverageMode : std::uint8_t { source_over, source };

// A run of pixels whose coverage is 255: row y, columns [left, right).
struct CoverageSpan final {
    std::int64_t y{};
    std::int64_t left{};
    std::int64_t right{};
};

// `full`, when not empty, names runs of the coverage that hold 255 (a
// generator records the runs it fills whole), by row and, within a row, by
// column. They are blended as blend_colour blends its interior, with no
// coverage read; the rest of each row as above. The bytes are those without
// them. A run out of that order, or overlapping one before it, is passed
// over (its pixels read their coverage); a run whose coverage is not 255 is
// a caller's error, which no blitter checks.
struct CoverageRow final {
    CoverageSource coverage{};
    StraightColour colour{};
    CoverageMode mode{CoverageMode::source_over};
    std::span<const CoverageSpan> full{};
};
[[nodiscard]] BlitStatus blend_coverage(const BlitTarget& target, const BlitClip& clip,
                                        std::span<const CoverageRow> rows) noexcept;

// blend_coverage fed as the coverage is made: a generator (generator
// kernels, a CoverageStream given) hands each reach of its coverage here and
// it is blended at once, with no coverage stored. The bytes are
// blend_coverage's over the coverage the reaches make, provided no pixel is
// reached twice (the scan converters reach each pixel of a fill once, as
// Skia's own blitters require). Reaches outside `area`, the clip's limit or
// the target are dropped.
class CoverageStream final {
public:
    CoverageStream();
    ~CoverageStream();
    CoverageStream(const CoverageStream&) = delete;
    CoverageStream& operator=(const CoverageStream&) = delete;
    CoverageStream(CoverageStream&&) noexcept;
    CoverageStream& operator=(CoverageStream&&) noexcept;

    // A blend of `colour` in `mode` begun over `target` under `clip` for
    // coverage within `area`: false when the target or clip is invalid
    // (nothing is drawn). A colour that draws nothing begins a blend that
    // drops every reach.
    [[nodiscard]] bool begin(const BlitTarget& target, const BlitClip& clip, const StraightColour& colour,
                             CoverageMode mode, const PixelRect& area) noexcept;
    // Row y, columns [left, right), coverage 255.
    void run(std::int64_t y, std::int64_t left, std::int64_t right) noexcept;
    // Rows [top, bottom), columns [left, right), coverage 255.
    void rows(std::int64_t top, std::int64_t bottom, std::int64_t left, std::int64_t right) noexcept;
    // Row y, columns [left, right), every pixel `coverage`.
    void constant(std::int64_t y, std::int64_t left, std::int64_t right, std::uint8_t coverage) noexcept;
    // Column x, rows [top, bottom), every pixel `coverage`.
    void column(std::int64_t x, std::int64_t top, std::int64_t bottom, std::uint8_t coverage) noexcept;
    // Row y, `count` pixels from column left, their coverages.
    void pixels(std::int64_t y, std::int64_t left, const std::uint8_t* coverage, std::size_t count) noexcept;
    // Row y from column left as runs (a scan converter's run-length row):
    // run i is lengths[i] pixels at coverages[i], the row ending at the first
    // length that is not positive; the coverages are indexed by the pixel
    // where each run starts (coverages[at], at the sum of the lengths before).
    void runs(std::int64_t y, std::int64_t left, const std::uint8_t* coverages, const std::int16_t* lengths) noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// A colour over a rectangle of whole pixels, source-over: the pixels
// blend_coverage writes for a coverage of 255 in every pixel of the
// rectangle, with no coverage made or read (a fill that is not opaque, a
// rectangle stroke's sides). alpha = colour alpha * clip, rounded once as
// above; an opaque colour where the clip covers whole is stored.
struct ColourRow final {
    PixelRect rect{};
    StraightColour colour{};
};
[[nodiscard]] BlitStatus blend_colour(const BlitTarget& target, const BlitClip& clip,
                                      std::span<const ColourRow> rows) noexcept;

// Scaled: the coverage shown across `shown_width` x `shown_height` device
// pixels from its (left, top) (zero for its own size), each device pixel's
// centre sampled bilinearly with 8-bit weights, 0 beyond its edges; the
// sample is then blended as blend_coverage blends a coverage byte.
struct ScaledCoverageRow final {
    CoverageSource coverage{};
    std::uint32_t shown_width{};
    std::uint32_t shown_height{};
    StraightColour colour{};
    CoverageMode mode{CoverageMode::source_over};
};
[[nodiscard]] BlitStatus blend_coverage_scaled(const BlitTarget& target, const BlitClip& clip,
                                               std::span<const ScaledCoverageRow> rows) noexcept;

// General affine: `map` takes coverage pixel coordinates (from its top-left,
// its left and top not read) to device pixels; the pixels whose centres land
// inside it are sampled as the affine pixels form samples.
struct AffineCoverageRow final {
    CoverageSource coverage{};
    AffineMap map{};
    StraightColour colour{};
    CoverageMode mode{CoverageMode::source_over};
};
[[nodiscard]] BlitStatus blend_coverage_affine(const BlitTarget& target, const BlitClip& clip,
                                               std::span<const AffineCoverageRow> rows) noexcept;

// ---------------------------------------------------------------------------
// The arithmetic's pieces, exposed for tests and for callers that quantize the
// same way.

// (value + 127) / 255 without a division, exact for value in 0..65535.
[[nodiscard]] constexpr std::uint32_t rounded_quotient_by_255(const std::uint32_t value) noexcept {
    const std::uint32_t biased = value + 128U;
    const std::uint32_t quotient = (biased + (biased >> 8U)) >> 8U;
    return quotient;
}

// An opacity in [0, 1] as the byte the blends read: floor(o * 255 + 0.5); NaN
// is 0, values outside [0, 1] are clamped.
[[nodiscard]] std::uint8_t opacity_byte(double opacity) noexcept;

// Compositing and Blending's soft-light function in integers: straight
// colours in 1/65536 in, B(backdrop, source) in 1/65536 out.
[[nodiscard]] std::uint32_t soft_light_term(std::uint32_t backdrop, std::uint32_t source) noexcept;

}  // namespace stx_skia::blit
