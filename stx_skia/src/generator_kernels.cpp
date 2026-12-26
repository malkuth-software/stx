// stx_skia's generators (include/stx_skia/generator_kernels.hpp). Shapes go
// through the scan converters skcpu::Draw calls (src/core/SkScan_AntiPath.cpp,
// SkScan_Path.cpp, SkScan_Antihair.cpp) into CoverageCapture, a blitter that
// keeps coverage bytes; paths are viewed through SkPathRaw over storage this
// file owns or the caller's path owns, so no path is built per call. Ramps,
// blur and glyph combining are integer or double loops of their own.

#include "stx_skia/generator_kernels.hpp"

#include "include/core/SkMatrix.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkPathTypes.h"
#include "include/core/SkPathUtils.h"
#include "src/core/SkBlitter.h"
#include "src/core/SkMask.h"
#include "src/core/SkPathEnums.h"
#include "src/core/SkPathPriv.h"
#include "src/core/SkPathRaw.h"
#include "src/core/SkPathRawShapes.h"
#include "src/core/SkRasterClip.h"
#include "src/core/SkScan.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <stxlib/math.hpp>

namespace stx_skia::kernels {

// The scratch objects' storage, which they keep private from callers.
class GeneratorAccess final {
public:
    static std::vector<std::uint8_t>& coverage(CoverageScratch& scratch) noexcept { return scratch.coverage_; }
    static std::vector<SkPoint>& points(CoverageScratch& scratch) noexcept { return scratch.points_; }
    static void set_view(CoverageScratch& scratch, const CoverageView& view) noexcept {
        scratch.view_ = view;
        scratch.span_count_ = 0U;
    }
    // The recorded runs in row, then column, order: the scan converter
    // blits a band of whole rows (blitRect) before the partial row above it
    // is flushed, so they arrive out of order.
    static void order_spans(CoverageScratch& scratch) noexcept;
    // Records a whole run of the coverage being written (dropped once the
    // capacity is reached: the runs are a hint).
    static void record_span(CoverageScratch& scratch, const blit::CoverageSpan& span) noexcept {
        if (scratch.span_count_ >= scratch.spans_.size()) return;
        scratch.spans_[scratch.span_count_] = span;
        scratch.span_count_ += 1U;
    }
    static std::vector<std::uint8_t>& pixels(PixelScratch& scratch) noexcept { return scratch.pixels_; }
    static void set_view(PixelScratch& scratch, const PixelView& view) noexcept { scratch.view_ = view; }
    static std::vector<std::uint8_t>& result(BlurScratch& scratch) noexcept { return scratch.result_; }
    static std::vector<std::uint8_t>& line(BlurScratch& scratch) noexcept { return scratch.line_; }
    static std::vector<std::uint8_t>& spare(BlurScratch& scratch) noexcept { return scratch.spare_; }
    static std::vector<std::uint32_t>& sums(BlurScratch& scratch) noexcept { return scratch.sums_; }
    static void set_view(BlurScratch& scratch, const CoverageView& view) noexcept { scratch.view_ = view; }
    // The converters' view of an admitted device path.
    static SkPathRaw raw(const DevicePath& path) noexcept;
    // `raw` as a DevicePath when every point is finite and within
    // device_coordinate_limit; its bounds are found again from those points.
    static std::optional<DevicePath> admit(const SkPathRaw& raw) noexcept;
};

namespace {

// Whether a device coordinate is one the converters may take.
bool admitted_coordinate(const float value) noexcept {
    const double coordinate = static_cast<double>(value);
    const bool admitted = std::isfinite(coordinate) && std::fabs(coordinate) <= device_coordinate_limit;
    return admitted;
}

} // namespace

namespace {

// Row, then column.
struct SpanBefore final {
    [[nodiscard]] bool operator()(const blit::CoverageSpan& first, const blit::CoverageSpan& second) const noexcept {
        if (first.y != second.y) return first.y < second.y;
        return first.left < second.left;
    }
};

} // namespace

void GeneratorAccess::order_spans(CoverageScratch& scratch) noexcept {
    blit::CoverageSpan* const first = scratch.spans_.data();
    std::sort(first, first + scratch.span_count_, SpanBefore{});
}

SkPathRaw GeneratorAccess::raw(const DevicePath& path) noexcept {
    const SkPathRaw raw{
        path.points_, path.verbs_, path.conics_, path.bounds_, path.fill_type_, path.convexity_, path.segment_masks_,
    };
    return raw;
}

std::optional<DevicePath> GeneratorAccess::admit(const SkPathRaw& raw) noexcept {
    const SkSpan<const SkPoint> points = raw.points();
    for (const SkPoint& point : points) {
        if (!admitted_coordinate(point.fX) || !admitted_coordinate(point.fY)) return std::nullopt;
    }
    DevicePath path{};
    path.points_ = points;
    path.verbs_ = raw.verbs();
    path.conics_ = raw.conics();
    // The bounds the converters trust are the points' own, not a caller's.
    path.bounds_ = SkRect::BoundsOrEmpty(points);
    path.fill_type_ = raw.fillType();
    path.convexity_ = raw.convexity();
    path.segment_masks_ = static_cast<std::uint8_t>(raw.segmentMasks());
    return path;
}

std::size_t DevicePath::point_count() const noexcept {
    return points_.size();
}

SkRect DevicePath::bounds() const noexcept {
    return bounds_;
}

bool DevicePath::empty() const noexcept {
    return verbs_.empty();
}

namespace {

// ---------------------------------------------------------------------------
// Areas and views.

std::int64_t area_width(const SkIRect& area) noexcept {
    const std::int64_t width = static_cast<std::int64_t>(area.fRight) - static_cast<std::int64_t>(area.fLeft);
    return width;
}

std::int64_t area_height(const SkIRect& area) noexcept {
    const std::int64_t height = static_cast<std::int64_t>(area.fBottom) - static_cast<std::int64_t>(area.fTop);
    return height;
}

// A generator's area: not empty, no side beyond maximum_generator_side.
bool valid_area(const SkIRect& area) noexcept {
    const std::int64_t width = area_width(area);
    const std::int64_t height = area_height(area);
    const bool valid = width > 0 && height > 0 && width <= maximum_generator_side && height <= maximum_generator_side;
    return valid;
}

std::size_t area_pixels(const SkIRect& area) noexcept {
    const std::size_t pixels = static_cast<std::size_t>(area_width(area)) * static_cast<std::size_t>(area_height(area));
    return pixels;
}

// The coverage scratch's bytes for `area`, cleared, and its view set to them;
// the caller checked the capacity.
std::uint8_t* begin_coverage(CoverageScratch& scratch, const SkIRect& area) noexcept {
    std::vector<std::uint8_t>& storage = GeneratorAccess::coverage(scratch);
    const std::size_t pixels = area_pixels(area);
    std::fill(storage.begin(), storage.begin() + static_cast<std::ptrdiff_t>(pixels), std::uint8_t{0U});
    CoverageView view{};
    view.pixels = std::span<const std::uint8_t>(storage.data(), pixels);
    view.row_bytes = static_cast<std::size_t>(area_width(area));
    view.width = static_cast<std::int32_t>(area_width(area));
    view.height = static_cast<std::int32_t>(area_height(area));
    view.left = area.fLeft;
    view.top = area.fTop;
    GeneratorAccess::set_view(scratch, view);
    return storage.data();
}

// The coverage scratch's bytes for `area` and its view set to them, not
// cleared: the caller writes every byte.
std::uint8_t* begin_coverage_rows(CoverageScratch& scratch, const SkIRect& area) noexcept {
    std::vector<std::uint8_t>& storage = GeneratorAccess::coverage(scratch);
    const std::size_t pixels = area_pixels(area);
    CoverageView view{};
    view.pixels = std::span<const std::uint8_t>(storage.data(), pixels);
    view.row_bytes = static_cast<std::size_t>(area_width(area));
    view.width = static_cast<std::int32_t>(area_width(area));
    view.height = static_cast<std::int32_t>(area_height(area));
    view.left = area.fLeft;
    view.top = area.fTop;
    GeneratorAccess::set_view(scratch, view);
    return storage.data();
}

void clear_view(CoverageScratch& scratch) noexcept {
    GeneratorAccess::set_view(scratch, CoverageView{});
}

// c + p * (255 - c) / 255: a second reach of a pixel joins the first as
// glyph coverage joins.
std::uint8_t combined(const std::uint32_t previous, const std::uint32_t coverage) noexcept {
    const std::uint32_t joined = coverage + previous * (255U - coverage) / 255U;
    return static_cast<std::uint8_t>(joined);
}

// ---------------------------------------------------------------------------
// The capture blitter: coverage bytes into rows `row_bytes` apart, the top-left
// byte at device pixel (left, top). The scan converter clips to the area, so
// every pixel it blits lies inside.

class CoverageCapture final : public SkBlitter {
public:
    // `spans`, when not null, records each run blitH fills whole: its bytes
    // are 255 and stay so (a later reach c of a pixel at 255 keeps 255).
    CoverageCapture(std::uint8_t* rows, const std::size_t row_bytes, const SkIRect& area,
                    CoverageScratch* const spans = nullptr) noexcept
        : rows_(rows), row_bytes_(row_bytes), area_(area), spans_(spans) {}

    void blitH(const std::int32_t x, const std::int32_t y, const std::int32_t width) override {
        std::uint8_t* const row = address(x, y);
        std::memset(row, 255, static_cast<std::size_t>(std::max(width, 0)));
        if (spans_ != nullptr && width > 0) {
            const blit::CoverageSpan span{y, x, static_cast<std::int64_t>(x) + width};
            GeneratorAccess::record_span(*spans_, span);
        }
    }

    void blitAntiH(std::int32_t x, const std::int32_t y, const SkAlpha antialias[], const int16_t runs[]) override {
        std::size_t at = 0U;
        for (;;) {
            const std::int32_t count = runs[at];
            if (count <= 0) break;
            const std::uint32_t alpha = antialias[at];
            if (alpha == 255U) {
                // A run at 255 is 255 whatever reached it before
                // (combined(p, 255) is 255): blitH's run.
                blitH(x, y, count);
            } else if (alpha != 0U) {
                std::uint8_t* const row = address(x, y);
                for (std::int32_t index = 0; index < count; ++index) row[index] = combined(row[index], alpha);
            }
            at += static_cast<std::size_t>(count);
            x += count;
        }
    }

    void blitV(const std::int32_t x, const std::int32_t y, const std::int32_t height, const SkAlpha alpha) override {
        for (std::int32_t row = 0; row < height; ++row) {
            std::uint8_t* const pixel = address(x, y + row);
            *pixel = combined(*pixel, alpha);
        }
    }

    void blitRect(const std::int32_t x, const std::int32_t y, const std::int32_t width,
                  const std::int32_t height) override {
        for (std::int32_t row = 0; row < height; ++row) blitH(x, y + row, width);
    }

    void blitAntiRect(const std::int32_t x, const std::int32_t y, const std::int32_t width, const std::int32_t height,
                      const SkAlpha left_alpha, const SkAlpha right_alpha) override {
        // x may be one left of the area when left_alpha is 0 (SkBlitter's
        // contract), so the left column is touched only when it has coverage.
        if (left_alpha > 0) blitV(x, y, height, left_alpha);
        if (width > 0) blitRect(x + 1, y, width, height);
        if (right_alpha > 0) blitV(x + 1 + width, y, height, right_alpha);
    }

    void blitAntiH2(const std::int32_t x, const std::int32_t y, const U8CPU first, const U8CPU second) override {
        std::uint8_t* const pixel = address(x, y);
        pixel[0] = combined(pixel[0], first);
        pixel[1] = combined(pixel[1], second);
    }

    void blitAntiV2(const std::int32_t x, const std::int32_t y, const U8CPU first, const U8CPU second) override {
        std::uint8_t* const upper = address(x, y);
        std::uint8_t* const lower = address(x, y + 1);
        *upper = combined(*upper, first);
        *lower = combined(*lower, second);
    }

    void blitMask(const SkMask& mask, const SkIRect& clip) override {
        if (mask.fFormat != SkMask::kA8_Format) {
            SkBlitter::blitMask(mask, clip);
            return;
        }
        for (std::int32_t y = clip.fTop; y < clip.fBottom; ++y) {
            const std::uint8_t* const source = mask.getAddr8(clip.fLeft, y);
            std::uint8_t* const row = address(clip.fLeft, y);
            const std::int32_t width = clip.width();
            for (std::int32_t index = 0; index < width; ++index) row[index] = combined(row[index], source[index]);
        }
    }

private:
    std::uint8_t* address(const std::int32_t x, const std::int32_t y) const noexcept {
        const std::size_t row = static_cast<std::size_t>(static_cast<std::int64_t>(y) - area_.fTop);
        const std::size_t column = static_cast<std::size_t>(static_cast<std::int64_t>(x) - area_.fLeft);
        std::uint8_t* const pixel = rows_ + row * row_bytes_ + column;
        return pixel;
    }

    std::uint8_t* rows_{};
    std::size_t row_bytes_{};
    SkIRect area_{};
    CoverageScratch* spans_{};
};

// The stream blitter: each reach handed to a blit::CoverageStream and
// blended at once. The converter reaches each pixel once, so no reach meets
// another and the stream's bytes are the capture's blended.
class StreamCapture final : public SkBlitter {
public:
    explicit StreamCapture(blit::CoverageStream& stream) noexcept : stream_(stream) {}

    void blitH(const std::int32_t x, const std::int32_t y, const std::int32_t width) override {
        if (width > 0) stream_.run(y, x, static_cast<std::int64_t>(x) + width);
    }

    void blitAntiH(std::int32_t x, const std::int32_t y, const SkAlpha antialias[], const int16_t runs[]) override {
        std::size_t at = 0U;
        for (;;) {
            const std::int32_t count = runs[at];
            if (count <= 0) break;
            const std::uint8_t alpha = antialias[at];
            if (alpha != 0U) stream_.constant(y, x, static_cast<std::int64_t>(x) + count, alpha);
            at += static_cast<std::size_t>(count);
            x += count;
        }
    }

    void blitV(const std::int32_t x, const std::int32_t y, const std::int32_t height, const SkAlpha alpha) override {
        if (alpha == 0U) return;
        for (std::int32_t row = 0; row < height; ++row) stream_.constant(y + row, x, x + 1, alpha);
    }

    void blitRect(const std::int32_t x, const std::int32_t y, const std::int32_t width,
                  const std::int32_t height) override {
        if (width > 0 && height > 0) {
            stream_.rows(y, static_cast<std::int64_t>(y) + height, x, static_cast<std::int64_t>(x) + width);
        }
    }

    void blitAntiRect(const std::int32_t x, const std::int32_t y, const std::int32_t width, const std::int32_t height,
                      const SkAlpha left_alpha, const SkAlpha right_alpha) override {
        if (left_alpha > 0) blitV(x, y, height, left_alpha);
        if (width > 0) blitRect(x + 1, y, width, height);
        if (right_alpha > 0) blitV(x + 1 + width, y, height, right_alpha);
    }

    void blitAntiH2(const std::int32_t x, const std::int32_t y, const U8CPU first, const U8CPU second) override {
        stream_.constant(y, x, static_cast<std::int64_t>(x) + 1, static_cast<std::uint8_t>(first));
        stream_.constant(y, static_cast<std::int64_t>(x) + 1, static_cast<std::int64_t>(x) + 2,
                         static_cast<std::uint8_t>(second));
    }

    void blitAntiV2(const std::int32_t x, const std::int32_t y, const U8CPU first, const U8CPU second) override {
        stream_.constant(y, x, static_cast<std::int64_t>(x) + 1, static_cast<std::uint8_t>(first));
        stream_.constant(static_cast<std::int64_t>(y) + 1, x, static_cast<std::int64_t>(x) + 1,
                         static_cast<std::uint8_t>(second));
    }

    void blitMask(const SkMask& mask, const SkIRect& clip) override {
        if (mask.fFormat != SkMask::kA8_Format) {
            SkBlitter::blitMask(mask, clip);
            return;
        }
        for (std::int32_t y = clip.fTop; y < clip.fBottom; ++y) {
            stream_.pixels(y, clip.fLeft, mask.getAddr8(clip.fLeft, y), static_cast<std::size_t>(clip.width()));
        }
    }

private:
    blit::CoverageStream& stream_;
};

// Scan converts `raw` into the scratch over `area` (checked by the caller).
// With a stream, into it.
GeneratorStatus fill_raw(const SkPathRaw& raw, const Edges edges, const SkIRect& area, CoverageScratch& scratch,
                         blit::CoverageStream* const stream = nullptr) {
    if (!raw.isInverseFillType()) {
        const SkIRect reach = raw.bounds().roundOut().makeOutset(1, 1);
        if (!SkIRect::Intersects(reach, area)) {
            clear_view(scratch);
            return GeneratorStatus::nothing;
        }
    }
    SkRasterClip clip;
    clip.setRect(area);
    if (stream != nullptr) {
        clear_view(scratch);
        StreamCapture capture(*stream);
        if (edges == Edges::antialiased) {
            SkScan::AntiFillPath(raw, clip, &capture);
        } else {
            SkScan::FillPath(raw, clip, &capture);
        }
        return GeneratorStatus::written;
    }
    std::uint8_t* const rows = begin_coverage(scratch, area);
    CoverageCapture capture(rows, static_cast<std::size_t>(area_width(area)), area, &scratch);
    if (edges == Edges::antialiased) {
        SkScan::AntiFillPath(raw, clip, &capture);
    } else {
        SkScan::FillPath(raw, clip, &capture);
    }
    GeneratorAccess::order_spans(scratch);
    return GeneratorStatus::written;
}

// ---------------------------------------------------------------------------
// Rows clear of the corners. Where a rounded rectangle's bounds lie on whole
// device pixels, a row clear of its corners is covered wholly between its
// sides and not at all beside them, antialiased or not: the scan converter
// writes 255 there and 0 beside. Those rows are written as runs, one pass,
// and only the rows through a corner are scan converted, the converter
// clipped to them. A band's edges cross its top and bottom only as the
// vertical sides, which clipping leaves as they are, so each corner row is
// the bytes the whole conversion writes. A rectangle has no corner rows.

// A rounded rectangle's bounds in whole pixels, and its straight rows
// [straight_top, straight_bottom), which pass clear of every corner.
struct WholeRows final {
    std::int64_t left{};
    std::int64_t top{};
    std::int64_t right{};
    std::int64_t bottom{};
    std::int64_t straight_top{};
    std::int64_t straight_bottom{};
};

// Coordinates up to 2^24 are whole in float.
constexpr double whole_rows_limit = 16777216.0;

bool whole_edge(const float edge) noexcept {
    const double value = static_cast<double>(edge);
    const bool whole = std::fabs(value) < whole_rows_limit && value == std::floor(value);
    return whole;
}

std::optional<WholeRows> whole_rows(const SkRRect& rrect) noexcept {
    const SkRect& bounds = rrect.rect();
    if (!whole_edge(bounds.fLeft) || !whole_edge(bounds.fTop) || !whole_edge(bounds.fRight) ||
        !whole_edge(bounds.fBottom)) {
        return std::nullopt;
    }
    const double top_reach = static_cast<double>(std::max(rrect.radii(SkRRect::kUpperLeft_Corner).fY,
                                                          rrect.radii(SkRRect::kUpperRight_Corner).fY));
    const double bottom_reach = static_cast<double>(std::max(rrect.radii(SkRRect::kLowerLeft_Corner).fY,
                                                             rrect.radii(SkRRect::kLowerRight_Corner).fY));
    WholeRows rows{};
    rows.left = static_cast<std::int64_t>(bounds.fLeft);
    rows.top = static_cast<std::int64_t>(bounds.fTop);
    rows.right = static_cast<std::int64_t>(bounds.fRight);
    rows.bottom = static_cast<std::int64_t>(bounds.fBottom);
    rows.straight_top = static_cast<std::int64_t>(std::ceil(static_cast<double>(bounds.fTop) + top_reach));
    const std::int64_t straight_bottom =
        static_cast<std::int64_t>(std::floor(static_cast<double>(bounds.fBottom) - bottom_reach));
    rows.straight_bottom = std::max(rows.straight_top, straight_bottom);
    return rows;
}

bool inside_rows(const WholeRows& rows, const std::int64_t y) noexcept {
    const bool inside = y >= rows.top && y < rows.bottom;
    return inside;
}

// Whether row y of `outer` less `inner` (inside it, or none) is runs.
bool straight_row(const WholeRows& outer, const WholeRows* const inner, const std::int64_t y) noexcept {
    if (!inside_rows(outer, y)) return true;
    if (y < outer.straight_top || y >= outer.straight_bottom) return false;
    if (inner == nullptr || !inside_rows(*inner, y)) return true;
    const bool straight = y >= (*inner).straight_top && y < (*inner).straight_bottom;
    return straight;
}

// Columns [from, to) of `area`'s row set to `value`, clamped to the row.
void set_columns(std::uint8_t* const row, const SkIRect& area, const std::int64_t from, const std::int64_t to,
                 const std::uint8_t value) noexcept {
    const std::int64_t first = std::max(from, static_cast<std::int64_t>(area.fLeft));
    const std::int64_t end = std::min(to, static_cast<std::int64_t>(area.fRight));
    if (first >= end) return;
    std::memset(row + (first - area.fLeft), value, static_cast<std::size_t>(end - first));
}

// Straight row y as runs: 255 across `outer`, 0 across `inner` and beside.
void write_straight_row(std::uint8_t* const row, const SkIRect& area, const WholeRows& outer,
                        const WholeRows* const inner, const std::int64_t y) noexcept {
    const std::size_t width = static_cast<std::size_t>(area_width(area));
    std::memset(row, 0, width);
    if (!inside_rows(outer, y)) return;
    set_columns(row, area, outer.left, outer.right, 255U);
    if (inner != nullptr && inside_rows(*inner, y)) set_columns(row, area, (*inner).left, (*inner).right, 0U);
}

// Straight row y's whole runs (write_straight_row's 255s), recorded.
void record_straight_row(CoverageScratch& scratch, const SkIRect& area, const WholeRows& outer,
                         const WholeRows* const inner, const std::int64_t y) noexcept {
    if (!inside_rows(outer, y)) return;
    const std::int64_t left = std::max(outer.left, static_cast<std::int64_t>(area.fLeft));
    const std::int64_t right = std::min(outer.right, static_cast<std::int64_t>(area.fRight));
    if (inner == nullptr || !inside_rows(*inner, y)) {
        if (left < right) GeneratorAccess::record_span(scratch, blit::CoverageSpan{y, left, right});
        return;
    }
    // The inner bounds held within the row's run, which they may miss.
    const std::int64_t gap_left = std::min(right, std::max(left, (*inner).left));
    const std::int64_t gap_right = std::max(gap_left, std::min(right, (*inner).right));
    if (left < gap_left) GeneratorAccess::record_span(scratch, blit::CoverageSpan{y, left, gap_left});
    if (gap_right < right) GeneratorAccess::record_span(scratch, blit::CoverageSpan{y, gap_right, right});
}

// `bytes` bytes copied in 16-byte steps and a tail, inline: a straight row
// is short more often than not, and a call per row would cost more than the
// copy.
void copy_row(std::uint8_t* const to, const std::uint8_t* const from, const std::size_t bytes) noexcept {
    std::size_t at = 0U;
    for (; at + 16U <= bytes; at += 16U) std::memcpy(to + at, from + at, 16U);
    for (; at < bytes; ++at) to[at] = from[at];
}

// The kinds of straight row: outside the outer bounds, across the outer
// shape alone, and across the ring. Rows of one kind are the same bytes.
enum class StraightKind : std::uint8_t { outside, outer, ring };

StraightKind straight_kind(const WholeRows& outer, const WholeRows* const inner, const std::int64_t y) noexcept {
    if (!inside_rows(outer, y)) return StraightKind::outside;
    if (inner != nullptr && inside_rows(*inner, y)) return StraightKind::ring;
    return StraightKind::outer;
}

// Rows [top, bottom) of `area` cleared and scan converted, the converter
// clipped to them.
// With a stream the band goes into it and `rows` is not touched.
void convert_band(const SkPathRaw& raw, const Edges edges, const SkIRect& area, std::uint8_t* const rows,
                  const std::int64_t top, const std::int64_t bottom, CoverageScratch& scratch,
                  blit::CoverageStream* const stream) {
    const SkIRect band = SkIRect::MakeLTRB(area.fLeft, static_cast<std::int32_t>(top), area.fRight,
                                           static_cast<std::int32_t>(bottom));
    SkRasterClip clip;
    clip.setRect(band);
    if (stream != nullptr) {
        StreamCapture capture(*stream);
        if (edges == Edges::antialiased) {
            SkScan::AntiFillPath(raw, clip, &capture);
        } else {
            SkScan::FillPath(raw, clip, &capture);
        }
        return;
    }
    const std::size_t row_bytes = static_cast<std::size_t>(area_width(area));
    std::memset(rows + static_cast<std::size_t>(top - area.fTop) * row_bytes, 0,
                static_cast<std::size_t>(bottom - top) * row_bytes);
    CoverageCapture capture(rows, row_bytes, area, &scratch);
    if (edges == Edges::antialiased) {
        SkScan::AntiFillPath(raw, clip, &capture);
    } else {
        SkScan::FillPath(raw, clip, &capture);
    }
}

// `raw` (`outer` less `inner`, inner inside outer or none) over `area`:
// straight rows as runs, each band of corner rows scan converted.
// Straight rows [top, bottom) of one kind into the stream as runs: across
// `outer`, less `inner` where the rows cross it, clamped to the area.
void stream_straight_rows(blit::CoverageStream& stream, const SkIRect& area, const WholeRows& outer,
                          const WholeRows* const inner, const std::int64_t top, const std::int64_t bottom) noexcept {
    if (!inside_rows(outer, top)) return;
    const std::int64_t left = std::max(outer.left, static_cast<std::int64_t>(area.fLeft));
    const std::int64_t right = std::min(outer.right, static_cast<std::int64_t>(area.fRight));
    if (left >= right) return;
    if (inner == nullptr || !inside_rows(*inner, top)) {
        stream.rows(top, bottom, left, right);
        return;
    }
    const std::int64_t gap_left = std::min(right, std::max(left, (*inner).left));
    const std::int64_t gap_right = std::max(gap_left, std::min(right, (*inner).right));
    if (left < gap_left) stream.rows(top, bottom, left, gap_left);
    if (gap_right < right) stream.rows(top, bottom, gap_right, right);
}

// fill_whole_rows into a stream: the straight rows as runs, a kind's rows
// together; each band of corner rows scan converted into it.
GeneratorStatus stream_whole_rows(const SkPathRaw& raw, const Edges edges, const WholeRows& outer,
                                  const WholeRows* const inner, const SkIRect& area, CoverageScratch& scratch,
                                  blit::CoverageStream& stream) {
    clear_view(scratch);
    const std::int64_t end = area.fBottom;
    std::int64_t band_top = end;
    std::int64_t straight_top = end;
    StraightKind straight{};
    for (std::int64_t y = area.fTop; y < end; ++y) {
        const bool is_straight = straight_row(outer, inner, y);
        const StraightKind kind = is_straight ? straight_kind(outer, inner, y) : StraightKind::outside;
        if (straight_top < y && (!is_straight || kind != straight)) {
            stream_straight_rows(stream, area, outer, inner, straight_top, y);
            straight_top = end;
        }
        if (!is_straight) {
            band_top = std::min(band_top, y);
            continue;
        }
        if (band_top < y) convert_band(raw, edges, area, nullptr, band_top, y, scratch, &stream);
        band_top = end;
        if (straight_top == end) {
            straight_top = y;
            straight = kind;
        }
    }
    if (straight_top < end) stream_straight_rows(stream, area, outer, inner, straight_top, end);
    if (band_top < end) convert_band(raw, edges, area, nullptr, band_top, end, scratch, &stream);
    return GeneratorStatus::written;
}

GeneratorStatus fill_whole_rows(const SkPathRaw& raw, const Edges edges, const WholeRows& outer,
                                const WholeRows* const inner, const SkIRect& area, CoverageScratch& scratch,
                                blit::CoverageStream* const stream = nullptr) {
    const SkIRect reach = raw.bounds().roundOut().makeOutset(1, 1);
    if (!SkIRect::Intersects(reach, area)) {
        clear_view(scratch);
        return GeneratorStatus::nothing;
    }
    if (stream != nullptr) return stream_whole_rows(raw, edges, outer, inner, area, scratch, *stream);
    std::uint8_t* const rows = begin_coverage_rows(scratch, area);
    const std::size_t row_bytes = static_cast<std::size_t>(area_width(area));
    const std::int64_t first = area.fTop;
    const std::int64_t end = area.fBottom;
    std::int64_t band_top = end;
    // The first row written of each straight kind, which the later rows of
    // that kind copy (at most one row per kind is built from runs).
    std::array<const std::uint8_t*, 3> made{};
    for (std::int64_t y = first; y < end; ++y) {
        if (!straight_row(outer, inner, y)) {
            band_top = std::min(band_top, y);
            continue;
        }
        if (band_top < y) convert_band(raw, edges, area, rows, band_top, y, scratch, nullptr);
        band_top = end;
        std::uint8_t* const row = rows + static_cast<std::size_t>(y - first) * row_bytes;
        const std::size_t kind = static_cast<std::size_t>(straight_kind(outer, inner, y));
        record_straight_row(scratch, area, outer, inner, y);
        if (made[kind] != nullptr) {
            copy_row(row, made[kind], row_bytes);
            continue;
        }
        write_straight_row(row, area, outer, inner, y);
        made[kind] = row;
    }
    if (band_top < end) convert_band(raw, edges, area, rows, band_top, end, scratch, nullptr);
    GeneratorAccess::order_spans(scratch);
    return GeneratorStatus::written;
}

// Whether `inner` lies within `outer`'s bounds.
bool rows_within(const WholeRows& inner, const WholeRows& outer) noexcept {
    const bool within = inner.left >= outer.left && inner.top >= outer.top && inner.right <= outer.right &&
                        inner.bottom <= outer.bottom;
    return within;
}

// The checks every shape generator makes first.
// A stream needs no room for the area.
GeneratorStatus check_shape_area(const SkIRect& area, const CoverageScratch& scratch,
                                 const blit::CoverageStream* const stream = nullptr) noexcept {
    if (!valid_area(area)) return GeneratorStatus::invalid;
    if (stream == nullptr && area_pixels(area) > scratch.area_capacity()) return GeneratorStatus::scratch_too_small;
    return GeneratorStatus::written;
}

bool finite_map(const DeviceMap& map) noexcept {
    const bool finite = std::isfinite(map.scale_x) && std::isfinite(map.scale_y) && std::isfinite(map.translate_x) &&
                        std::isfinite(map.translate_y);
    return finite;
}

SkPoint mapped_point(const DeviceMap& map, const SkPoint point) noexcept {
    const SkPoint device = SkPoint::Make(map.scale_x * point.fX + map.translate_x,
                                         map.scale_y * point.fY + map.translate_y);
    return device;
}

// Two rounded rectangles' raw paths as one even-odd path: SkPathRawShapes
// keeps at most 13 points, 10 verbs and 4 conic weights per rounded
// rectangle.
struct PairedRaw final {
    std::array<SkPoint, 26> points{};
    std::array<SkPathVerb, 20> verbs{};
    std::array<float, 8> conics{};
    std::size_t point_count{};
    std::size_t verb_count{};
    std::size_t conic_count{};
};

bool append_raw(PairedRaw& paired, const SkPathRaw& raw) noexcept {
    const SkSpan<const SkPoint> points = raw.points();
    const SkSpan<const SkPathVerb> verbs = raw.verbs();
    const SkSpan<const float> conics = raw.conics();
    if (paired.point_count + points.size() > paired.points.size() ||
        paired.verb_count + verbs.size() > paired.verbs.size() ||
        paired.conic_count + conics.size() > paired.conics.size()) {
        return false;
    }
    std::copy(points.begin(), points.end(), paired.points.begin() + static_cast<std::ptrdiff_t>(paired.point_count));
    std::copy(verbs.begin(), verbs.end(), paired.verbs.begin() + static_cast<std::ptrdiff_t>(paired.verb_count));
    std::copy(conics.begin(), conics.end(), paired.conics.begin() + static_cast<std::ptrdiff_t>(paired.conic_count));
    paired.point_count += points.size();
    paired.verb_count += verbs.size();
    paired.conic_count += conics.size();
    return true;
}

// ---------------------------------------------------------------------------
// Ramps.

std::uint32_t ramp_word(const double red, const double green, const double blue, const double alpha) noexcept {
    const double held_alpha = std::clamp(alpha, 0.0, 255.0);
    const std::uint32_t a = static_cast<std::uint32_t>(std::lround(held_alpha));
    const std::uint32_t r = static_cast<std::uint32_t>(std::lround(std::clamp(red, 0.0, 255.0) * held_alpha / 255.0));
    const std::uint32_t g =
        static_cast<std::uint32_t>(std::lround(std::clamp(green, 0.0, 255.0) * held_alpha / 255.0));
    const std::uint32_t b = static_cast<std::uint32_t>(std::lround(std::clamp(blue, 0.0, 255.0) * held_alpha / 255.0));
    const std::uint32_t word = (a << 24U) | (r << 16U) | (g << 8U) | b;
    return word;
}

// The chunk a ramp is worked in: positions, then entries, then words.
constexpr std::size_t ramp_chunk = 64U;

// Positions are NaN where a point has none (a focal gradient's outside);
// entries are -1 where the pixel is transparent.
void spread_positions(const double* positions, std::int32_t* entries, const std::size_t count,
                      const GradientSpread spread) noexcept {
    const double last = static_cast<double>(ramp_entries - 1U);
    switch (spread) {
    case GradientSpread::pad:
        for (std::size_t index = 0U; index < count; ++index) {
            const double t = positions[index];
            const bool defined = t == t;
            const double held = defined ? std::clamp(t, 0.0, 1.0) : 0.0;
            entries[index] = defined ? static_cast<std::int32_t>(std::lround(held * last)) : -1;
        }
        return;
    case GradientSpread::repeat:
        for (std::size_t index = 0U; index < count; ++index) {
            const double t = positions[index];
            const bool defined = std::isfinite(t);
            const double fraction = defined ? t - std::floor(t) : 0.0;
            entries[index] = defined ? static_cast<std::int32_t>(std::lround(fraction * last)) : -1;
        }
        return;
    case GradientSpread::reflect:
        for (std::size_t index = 0U; index < count; ++index) {
            const double t = positions[index];
            const bool defined = std::isfinite(t);
            const double cycle = defined ? t - 2.0 * std::floor(t * 0.5) : 0.0;
            const double folded = 1.0 - std::abs(cycle - 1.0);
            entries[index] = defined ? static_cast<std::int32_t>(std::lround(folded * last)) : -1;
        }
        return;
    case GradientSpread::decal:
        for (std::size_t index = 0U; index < count; ++index) {
            const double t = positions[index];
            const bool inside = t >= 0.0 && t <= 1.0;
            entries[index] = inside ? static_cast<std::int32_t>(std::lround(t * last)) : -1;
        }
        return;
    }
    // An unknown spread draws transparent.
    std::fill(entries, entries + count, -1);
}

void ramp_words(const std::int32_t* entries, std::uint8_t* out, const std::size_t count,
                const std::array<std::uint32_t, ramp_entries>& table) noexcept {
    for (std::size_t index = 0U; index < count; ++index) {
        const std::int32_t entry = entries[index];
        const std::uint32_t word = entry >= 0 ? table[static_cast<std::size_t>(entry)] : 0U;
        std::memcpy(out + index * 4U, &word, sizeof(word));
    }
}

// One chunk's positions along a row: device pixels x0 .. x0 + count - 1 of
// device row y, mapped back to gradient coordinates.
struct RowPlace final {
    double local_y{};
    double first_local_x{};
    double step_x{};
};

RowPlace row_place(const DeviceMap& map, const std::int64_t x0, const std::int64_t y) noexcept {
    RowPlace place{};
    const double scale_x = static_cast<double>(map.scale_x);
    const double scale_y = static_cast<double>(map.scale_y);
    place.local_y = (static_cast<double>(y) + 0.5 - static_cast<double>(map.translate_y)) / scale_y;
    place.first_local_x = (static_cast<double>(x0) + 0.5 - static_cast<double>(map.translate_x)) / scale_x;
    place.step_x = 1.0 / scale_x;
    return place;
}

void linear_positions(const LinearGradient& linear, const RowPlace& place, double* positions,
                      const std::size_t count) noexcept {
    const double dx = static_cast<double>(linear.to.fX) - static_cast<double>(linear.from.fX);
    const double dy = static_cast<double>(linear.to.fY) - static_cast<double>(linear.from.fY);
    const double length_squared = dx * dx + dy * dy;
    const double offset_y = (place.local_y - static_cast<double>(linear.from.fY)) * dy;
    for (std::size_t index = 0U; index < count; ++index) {
        const double local_x = place.first_local_x + static_cast<double>(index) * place.step_x;
        const double along = (local_x - static_cast<double>(linear.from.fX)) * dx + offset_y;
        positions[index] = along / length_squared;
    }
}

void radial_positions(const RadialGradient& radial, const RowPlace& place, double* positions,
                      const std::size_t count) noexcept {
    const double dy = place.local_y - static_cast<double>(radial.centre.fY);
    const double radius = static_cast<double>(radial.radius);
    for (std::size_t index = 0U; index < count; ++index) {
        const double local_x = place.first_local_x + static_cast<double>(index) * place.step_x;
        const double dx = local_x - static_cast<double>(radial.centre.fX);
        positions[index] = std::sqrt(dx * dx + dy * dy) / radius;
    }
}

void conic_positions(const ConicGradient& conic, const RowPlace& place, double* positions,
                     const std::size_t count) noexcept {
    const double dy = place.local_y - static_cast<double>(conic.centre.fY);
    const double start = static_cast<double>(conic.start_degrees);
    const double span = static_cast<double>(conic.end_degrees) - start;
    const double degrees_per_radian = 180.0 / 3.14159265358979323846;
    for (std::size_t index = 0U; index < count; ++index) {
        const double local_x = place.first_local_x + static_cast<double>(index) * place.step_x;
        const double dx = local_x - static_cast<double>(conic.centre.fX);
        const double angle = stxlib::math::atan2(dy, dx) * degrees_per_radian;
        const double turned = angle < 0.0 ? angle + 360.0 : angle;
        positions[index] = (turned - start) / span;
    }
}

void focal_positions(const FocalGradient& focal, const RowPlace& place, double* positions,
                     const std::size_t count) noexcept {
    const double dx = static_cast<double>(focal.centre.fX) - static_cast<double>(focal.focal.fX);
    const double dy = static_cast<double>(focal.centre.fY) - static_cast<double>(focal.focal.fY);
    const double start_radius = static_cast<double>(focal.focal_radius);
    const double growth = static_cast<double>(focal.radius) - start_radius;
    const double a = dx * dx + dy * dy - growth * growth;
    const double qy = place.local_y - static_cast<double>(focal.focal.fY);
    const double none = std::nan("");
    for (std::size_t index = 0U; index < count; ++index) {
        const double local_x = place.first_local_x + static_cast<double>(index) * place.step_x;
        const double qx = local_x - static_cast<double>(focal.focal.fX);
        // |q - t d| = r0 + t g (g = r - r0):
        //   t^2 (d.d - g^2) - 2 t (q.d + r0 g) + (q.q - r0^2) = 0,
        // the larger root whose radius r0 + t g is not negative.
        const double b = qx * dx + qy * dy + start_radius * growth;
        const double c = qx * qx + qy * qy - start_radius * start_radius;
        double t = none;
        if (std::abs(a) < 1e-12) {
            if (std::abs(b) > 1e-12) {
                const double only = c / (2.0 * b);
                if (start_radius + only * growth >= 0.0) t = only;
            }
        } else {
            const double discriminant = b * b - a * c;
            if (discriminant >= 0.0) {
                const double root = std::sqrt(discriminant);
                const double larger = std::max((b + root) / a, (b - root) / a);
                const double smaller = std::min((b + root) / a, (b - root) / a);
                if (start_radius + larger * growth >= 0.0) {
                    t = larger;
                } else if (start_radius + smaller * growth >= 0.0) {
                    t = smaller;
                }
            }
        }
        positions[index] = t;
    }
}

bool valid_geometry(const GradientGeometry& geometry) noexcept {
    if (const LinearGradient* linear = std::get_if<LinearGradient>(&geometry)) {
        const double dx = static_cast<double>((*linear).to.fX) - static_cast<double>((*linear).from.fX);
        const double dy = static_cast<double>((*linear).to.fY) - static_cast<double>((*linear).from.fY);
        const bool valid = (*linear).from.isFinite() && (*linear).to.isFinite() && dx * dx + dy * dy > 0.0;
        return valid;
    }
    if (const RadialGradient* radial = std::get_if<RadialGradient>(&geometry)) {
        const bool valid = (*radial).centre.isFinite() && std::isfinite((*radial).radius) && (*radial).radius > 0.0F;
        return valid;
    }
    if (const ConicGradient* conic = std::get_if<ConicGradient>(&geometry)) {
        const bool valid = (*conic).centre.isFinite() && std::isfinite((*conic).start_degrees) &&
                           std::isfinite((*conic).end_degrees) && (*conic).end_degrees != (*conic).start_degrees;
        return valid;
    }
    if (const FocalGradient* focal = std::get_if<FocalGradient>(&geometry)) {
        const bool valid = (*focal).focal.isFinite() && (*focal).centre.isFinite() &&
                           std::isfinite((*focal).radius) && (*focal).radius > 0.0F &&
                           std::isfinite((*focal).focal_radius) && (*focal).focal_radius >= 0.0F;
        return valid;
    }
    return false;
}

void geometry_positions(const GradientGeometry& geometry, const RowPlace& place, double* positions,
                        const std::size_t count) noexcept {
    if (const LinearGradient* linear = std::get_if<LinearGradient>(&geometry)) {
        linear_positions(*linear, place, positions, count);
    } else if (const RadialGradient* radial = std::get_if<RadialGradient>(&geometry)) {
        radial_positions(*radial, place, positions, count);
    } else if (const ConicGradient* conic = std::get_if<ConicGradient>(&geometry)) {
        conic_positions(*conic, place, positions, count);
    } else if (const FocalGradient* focal = std::get_if<FocalGradient>(&geometry)) {
        focal_positions(*focal, place, positions, count);
    } else {
        std::fill(positions, positions + count, std::nan(""));
    }
}

// The pixel scratch's bytes for `area` and its view set to them; the caller
// checked the capacity.
std::uint8_t* begin_pixels(PixelScratch& scratch, const SkIRect& area) noexcept {
    std::vector<std::uint8_t>& storage = GeneratorAccess::pixels(scratch);
    const std::size_t bytes = area_pixels(area) * 4U;
    PixelView view{};
    view.pixels = std::span<const std::uint8_t>(storage.data(), bytes);
    view.row_bytes = static_cast<std::size_t>(area_width(area)) * 4U;
    view.width = static_cast<std::int32_t>(area_width(area));
    view.height = static_cast<std::int32_t>(area_height(area));
    view.left = area.fLeft;
    view.top = area.fTop;
    GeneratorAccess::set_view(scratch, view);
    return storage.data();
}

// ---------------------------------------------------------------------------
// Blur.

// Prepare one divisor per filter, shared across rows, columns and passes.
// For d <= 255 and n = sum + floor(d/2), n*d < 2^24. Rounding 2^24/d
// up adds less than n/2^24 < 1/d to the quotient. Its integer part is
// therefore unchanged, and the product is below 2^32 (n <= 255.5*d).
struct BoxWindow final {
    std::uint32_t width;
    std::uint32_t scale;
    explicit BoxWindow(std::int32_t size) noexcept : width(static_cast<std::uint32_t>(size)),
        scale(width <= 255U ? ((1U << 24U) + width - 1U) / width : 0U) {}
};

// Each line includes the filter's margin at both ends. Only the two
// short edges need zero extension. In between, adjacent output pixels
// subtract adjacent entries in two spans of the same prefix table.
void box_pass(const std::uint8_t* in, std::uint8_t* out, std::uint32_t* sums, const std::int32_t length,
              const std::int32_t low, const std::int32_t high, BoxWindow window) noexcept {
    sums[0] = 0U;
    for (std::int32_t index = 0; index < length; ++index) {
        sums[index + 1] = sums[index] + in[index];
    }
    const std::uint32_t bias = window.width / 2U;
    const std::int32_t first = -low;
    const std::int32_t end = length - high;
    for (std::int32_t i = 0; i < first; ++i) {
        out[i] = static_cast<std::uint8_t>((sums[i + high + 1] + bias) / window.width);
    }
    if (window.scale != 0U) {
        for (std::int32_t i = first; i < end; ++i) {
            const std::uint32_t total = sums[i + high + 1] - sums[i + low];
            out[i] = static_cast<std::uint8_t>(((total + bias) * window.scale) >> 24U);
        }
    } else {
        for (std::int32_t i = first; i < end; ++i) {
            const std::uint32_t total = sums[i + high + 1] - sums[i + low];
            out[i] = static_cast<std::uint8_t>((total + bias) / window.width);
        }
    }
    for (std::int32_t i = end; i < length; ++i) {
        out[i] = static_cast<std::uint8_t>((sums[length] - sums[i + low] + bias) / window.width);
    }
}

// The box size SVG's feGaussianBlur takes for sigma.
std::int32_t box_size(const float sigma) noexcept {
    const double factor = 3.0 * std::sqrt(2.0 * 3.14159265358979323846) / 4.0;
    const std::int32_t size = static_cast<std::int32_t>(std::floor(static_cast<double>(sigma) * factor + 0.5));
    return size;
}

// Each pass writes directly into the next pass's input. The third
// output stays in dest, including when dest is the final row.
void three_boxes(std::uint8_t* line, std::uint8_t* dest, std::uint32_t* sums, const std::int32_t length,
                 BoxWindow box, BoxWindow last) noexcept {
    const std::int32_t half = static_cast<std::int32_t>(box.width / 2U);
    const std::int32_t opposite = static_cast<std::int32_t>(box.width) - 1 - half;
    box_pass(line, dest, sums, length, -half, opposite, box);
    box_pass(dest, line, sums, length, -opposite, half, box);
    box_pass(line, dest, sums, length, -half, half, last);
}

// ---------------------------------------------------------------------------
// Glyphs.

bool valid_glyph(const GlyphMask& glyph) noexcept {
    if (glyph.width < 0 || glyph.height < 0) return false;
    if (glyph.width == 0 || glyph.height == 0) return true;
    const std::size_t row_pixels = static_cast<std::size_t>(glyph.width);
    if (glyph.row_bytes < row_pixels || glyph.pixels.size() < row_pixels) return false;
    const std::size_t last_row = static_cast<std::size_t>(glyph.height) - 1U;
    const bool fits = last_row <= (glyph.pixels.size() - row_pixels) / glyph.row_bytes;
    return fits;
}

SkIRect glyph_bounds(const GlyphMask& glyph) noexcept {
    const SkIRect bounds = SkIRect::MakeXYWH(glyph.left, glyph.top, glyph.width, glyph.height);
    return bounds;
}

std::int64_t floor_div_64(const std::int64_t value) noexcept {
    std::int64_t quotient = value / 64;
    if (value % 64 != 0 && value < 0) --quotient;
    return quotient;
}

}  // namespace

// ---------------------------------------------------------------------------
// Views and scratch.

blit::CoverageSource coverage_source(const CoverageView& view) noexcept {
    blit::CoverageSource source{};
    source.pixels = view.pixels;
    source.width = static_cast<std::uint32_t>(std::max(view.width, 0));
    source.height = static_cast<std::uint32_t>(std::max(view.height, 0));
    source.row_bytes = view.row_bytes;
    source.left = view.left;
    source.top = view.top;
    return source;
}

blit::PixelSource pixel_source(const PixelView& view) noexcept {
    blit::PixelSource source{};
    source.pixels = view.pixels;
    source.width = static_cast<std::uint32_t>(std::max(view.width, 0));
    source.height = static_cast<std::uint32_t>(std::max(view.height, 0));
    source.row_bytes = view.row_bytes;
    return source;
}

void CoverageScratch::reserve(const std::size_t area_pixels_wanted, const std::size_t points) {
    // Held already: nothing allocated, the view forgotten.
    if (coverage_.size() >= area_pixels_wanted && points_.size() >= points) {
        span_count_ = 0U;
        view_ = CoverageView{};
        return;
    }
    // Both grow before either is published, so a failure leaves the sizes.
    const std::size_t coverage_size = std::max(coverage_.size(), area_pixels_wanted);
    const std::size_t point_size = std::max(points_.size(), points);
    // Room for whole runs: one per 16 pixels of the area, and some.
    const std::size_t span_size = std::max(spans_.size(), coverage_size / 16U + 256U);
    std::vector<std::uint8_t> coverage(coverage_size);
    std::vector<SkPoint> mapped(point_size);
    std::vector<blit::CoverageSpan> spans(span_size);
    coverage_ = std::move(coverage);
    points_ = std::move(mapped);
    spans_ = std::move(spans);
    span_count_ = 0U;
    view_ = CoverageView{};
}

std::size_t CoverageScratch::area_capacity() const noexcept {
    return coverage_.size();
}

std::size_t CoverageScratch::point_capacity() const noexcept {
    return points_.size();
}

CoverageView CoverageScratch::view() const& noexcept {
    CoverageView view = view_;
    view.full = std::span<const blit::CoverageSpan>(spans_.data(), span_count_);
    return view;
}

void PixelScratch::reserve(const std::size_t area_pixels_wanted) {
    const std::size_t bytes = std::max(pixels_.size(), area_pixels_wanted * 4U);
    std::vector<std::uint8_t> pixels(bytes);
    pixels_ = std::move(pixels);
    view_ = PixelView{};
}

std::size_t PixelScratch::area_capacity() const noexcept {
    return pixels_.size() / 4U;
}

PixelView PixelScratch::view() const& noexcept {
    return view_;
}

void BlurScratch::reserve(const std::size_t area_pixels_wanted, const std::int32_t longest_side) {
    const std::size_t result_size = std::max(result_.size(), area_pixels_wanted);
    const std::int32_t side = std::max(side_capacity_, std::max(longest_side, 0));
    const std::size_t line_size = static_cast<std::size_t>(side);
    std::vector<std::uint8_t> result(result_size);
    std::vector<std::uint8_t> line(line_size);
    std::vector<std::uint8_t> spare(line_size);
    std::vector<std::uint32_t> sums(line_size + 1U);
    result_ = std::move(result);
    line_ = std::move(line);
    spare_ = std::move(spare);
    sums_ = std::move(sums);
    side_capacity_ = side;
    view_ = CoverageView{};
}

std::size_t BlurScratch::area_capacity() const noexcept {
    return result_.size();
}

std::int32_t BlurScratch::side_capacity() const noexcept {
    return side_capacity_;
}

CoverageView BlurScratch::view() const& noexcept {
    return view_;
}

// ---------------------------------------------------------------------------
// Shapes.

GeneratorStatus rrect_coverage(const DeviceMap& map, const SkRRect& rrect, const Edges edges, const SkIRect& area,
                               CoverageScratch& scratch, blit::CoverageStream* const stream) {
    const GeneratorStatus checked = check_shape_area(area, scratch, stream);
    if (checked != GeneratorStatus::written) return checked;
    if (!finite_map(map)) return GeneratorStatus::invalid;
    const std::optional<SkRRect> device = rrect.transform(map_matrix(map));
    if (!device.has_value()) return GeneratorStatus::invalid;
    if ((*device).isEmpty()) {
        clear_view(scratch);
        return GeneratorStatus::nothing;
    }
    const SkPathRawShapes::RRect raw(*device);
    // Hard edges take the runs on a rectangle only: the aliased converter
    // clipped to a band builds a corner's edges another way (it chops the
    // conic against the clip), so its corner rows may differ by a pixel.
    const std::optional<WholeRows> rows = whole_rows(*device);
    if (rows.has_value() && (edges == Edges::antialiased || (*device).isRect())) {
        return fill_whole_rows(raw, edges, *rows, nullptr, area, scratch, stream);
    }
    const GeneratorStatus status = fill_raw(raw, edges, area, scratch, stream);
    return status;
}

std::optional<blit::PixelRect> rrect_whole_rows(const DeviceMap& map, const SkRRect& rrect) noexcept {
    if (!finite_map(map)) return std::nullopt;
    const std::optional<SkRRect> device = rrect.transform(map_matrix(map));
    if (!device.has_value() || (*device).isEmpty()) return std::nullopt;
    const std::optional<WholeRows> rows = whole_rows(*device);
    if (!rows.has_value() || (*rows).straight_top >= (*rows).straight_bottom) return std::nullopt;
    const blit::PixelRect whole{(*rows).left, (*rows).straight_top, (*rows).right, (*rows).straight_bottom};
    return whole;
}

GeneratorStatus drrect_coverage(const DeviceMap& map, const SkRRect& outer, const SkRRect& inner, const SkIRect& area,
                                CoverageScratch& scratch, blit::CoverageStream* const stream) {
    const GeneratorStatus checked = check_shape_area(area, scratch, stream);
    if (checked != GeneratorStatus::written) return checked;
    if (!finite_map(map)) return GeneratorStatus::invalid;
    const SkMatrix matrix = map_matrix(map);
    const std::optional<SkRRect> device_outer = outer.transform(matrix);
    const std::optional<SkRRect> device_inner = inner.transform(matrix);
    if (!device_outer.has_value() || !device_inner.has_value()) return GeneratorStatus::invalid;
    if ((*device_outer).isEmpty()) {
        clear_view(scratch);
        return GeneratorStatus::nothing;
    }
    const std::optional<WholeRows> outer_rows = whole_rows(*device_outer);
    if ((*device_inner).isEmpty()) {
        const SkPathRawShapes::RRect outline(*device_outer);
        const std::optional<DevicePath> admitted = GeneratorAccess::admit(outline);
        if (!admitted.has_value()) return GeneratorStatus::invalid;
        const SkPathRaw raw = GeneratorAccess::raw(*admitted);
        if (outer_rows.has_value()) {
            return fill_whole_rows(raw, Edges::antialiased, *outer_rows, nullptr, area, scratch, stream);
        }
        const GeneratorStatus status = fill_raw(raw, Edges::antialiased, area, scratch, stream);
        return status;
    }
    const SkPathRawShapes::RRect outer_raw(*device_outer, SkPathDirection::kCW);
    const SkPathRawShapes::RRect inner_raw(*device_inner, SkPathDirection::kCCW);
    PairedRaw paired{};
    if (!append_raw(paired, outer_raw) || !append_raw(paired, inner_raw)) return GeneratorStatus::invalid;
    const SkPathRaw pair{
        SkSpan<const SkPoint>(paired.points.data(), paired.point_count),
        SkSpan<const SkPathVerb>(paired.verbs.data(), paired.verb_count),
        SkSpan<const float>(paired.conics.data(), paired.conic_count),
        outer_raw.bounds(),
        SkPathFillType::kEvenOdd,
        SkPathConvexity::kConcave,
        static_cast<std::uint8_t>(outer_raw.segmentMasks() | inner_raw.segmentMasks()),
    };
    const std::optional<DevicePath> admitted = GeneratorAccess::admit(pair);
    if (!admitted.has_value()) return GeneratorStatus::invalid;
    const SkPathRaw raw = GeneratorAccess::raw(*admitted);
    const std::optional<WholeRows> inner_rows = whole_rows(*device_inner);
    if (outer_rows.has_value() && inner_rows.has_value() && rows_within(*inner_rows, *outer_rows)) {
        return fill_whole_rows(raw, Edges::antialiased, *outer_rows, &*inner_rows, area, scratch, stream);
    }
    const GeneratorStatus status = fill_raw(raw, Edges::antialiased, area, scratch, stream);
    return status;
}

GeneratorStatus stroke_rrect_coverage(const DeviceMap& map, const SkRRect& rrect, const float width,
                                      const SkIRect& area, CoverageScratch& scratch,
                                      blit::CoverageStream* const stream) {
    if (!std::isfinite(width) || width <= 0.0F) return GeneratorStatus::invalid;
    const float half = width * 0.5F;
    SkRRect outer;
    rrect.outset(half, half, &outer);
    SkRRect inner;
    rrect.inset(half, half, &inner);
    const GeneratorStatus status = drrect_coverage(map, outer, inner, area, scratch, stream);
    return status;
}

GeneratorStatus line_coverage(const DeviceMap& map, const SkPoint from, const SkPoint to, const float width,
                              const SkPaint::Cap cap, const SkIRect& area, CoverageScratch& scratch) {
    const GeneratorStatus checked = check_shape_area(area, scratch);
    if (checked != GeneratorStatus::written) return checked;
    if (!finite_map(map) || !from.isFinite() || !to.isFinite() || !std::isfinite(width) || width < 0.0F) {
        return GeneratorStatus::invalid;
    }
    if (width == 0.0F) {
        // The device hairline.
        const std::array<SkPoint, 2> ends{mapped_point(map, from), mapped_point(map, to)};
        const SkIRect reach = SkRect::BoundsOrEmpty(SkSpan<const SkPoint>(ends.data(), ends.size()))
                                  .roundOut()
                                  .makeOutset(2, 2);
        if (!SkIRect::Intersects(reach, area)) {
            clear_view(scratch);
            return GeneratorStatus::nothing;
        }
        std::uint8_t* const rows = begin_coverage(scratch, area);
        SkRasterClip clip;
        clip.setRect(area);
        CoverageCapture capture(rows, static_cast<std::size_t>(area_width(area)), area);
        SkScan::AntiHairLine(SkSpan<const SkPoint>(ends.data(), ends.size()), clip, &capture);
        return GeneratorStatus::written;
    }
    // The outline the canvas fills for this line (SkCanvas::drawLine reaches
    // skcpu::Draw::drawPath with a stroke paint): Skia's stroker, run in the
    // line's own coordinates at the map's resolution scale, then mapped, its
    // convexity found from the device points. An outline built here by hand
    // matches the exact line, not the canvas: the stroker finds the normal
    // and the caps in float.
    SkPaint paint;
    paint.setAntiAlias(true);
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(width);
    paint.setStrokeCap(cap);
    const SkMatrix matrix = map_matrix(map);
    SkPathBuilder builder;
    if (!skpathutils::FillPathWithPaint(SkPath::Line(from, to), paint, &builder, nullptr, matrix)) {
        return GeneratorStatus::invalid;
    }
    builder.transform(matrix);
    const std::optional<SkPathRaw> raw = SkPathPriv::Raw(builder, SkResolveConvexity::kYes);
    if (!raw.has_value()) return GeneratorStatus::invalid;
    if ((*raw).empty()) {
        clear_view(scratch);
        return GeneratorStatus::nothing;
    }
    for (const SkPoint& point : (*raw).points()) {
        if (!point.isFinite()) return GeneratorStatus::invalid;
    }
    const GeneratorStatus status = fill_raw(*raw, Edges::antialiased, area, scratch);
    return status;
}

MappedPath device_path(const DeviceMap& map, const SkPath& path, CoverageScratch& scratch) {
    MappedPath mapped{};
    if (!finite_map(map)) return mapped;
    const std::optional<SkPathRaw> source = SkPathPriv::Raw(path, SkResolveConvexity::kYes);
    if (!source.has_value()) return mapped;
    const SkSpan<const SkPoint> points = (*source).points();
    if (points.size() > scratch.point_capacity()) {
        mapped.status = GeneratorStatus::scratch_too_small;
        return mapped;
    }
    std::vector<SkPoint>& storage = GeneratorAccess::points(scratch);
    for (std::size_t index = 0U; index < points.size(); ++index) storage[index] = mapped_point(map, points[index]);
    // A map that mirrors one axis reverses a convex path's direction.
    SkPathConvexity convexity = (*source).convexity();
    const bool mirrored = (map.scale_x < 0.0F) != (map.scale_y < 0.0F);
    if (mirrored && convexity == SkPathConvexity::kConvex_CW) {
        convexity = SkPathConvexity::kConvex_CCW;
    } else if (mirrored && convexity == SkPathConvexity::kConvex_CCW) {
        convexity = SkPathConvexity::kConvex_CW;
    }
    const SkPathRaw device{
        SkSpan<const SkPoint>(storage.data(), points.size()),
        (*source).verbs(),
        (*source).conics(),
        SkRect::MakeEmpty(),
        (*source).fillType(),
        convexity,
        static_cast<std::uint8_t>((*source).segmentMasks()),
    };
    const std::optional<DevicePath> admitted = GeneratorAccess::admit(device);
    if (!admitted.has_value()) return mapped;
    mapped.status = GeneratorStatus::written;
    mapped.path = *admitted;
    return mapped;
}

GeneratorStatus path_coverage(const DevicePath& path, const Edges edges, const SkIRect& area,
                              CoverageScratch& scratch, blit::CoverageStream* const stream) {
    const GeneratorStatus checked = check_shape_area(area, scratch, stream);
    if (checked != GeneratorStatus::written) return checked;
    const SkPathRaw raw = GeneratorAccess::raw(path);
    if (raw.empty() && !raw.isInverseFillType()) {
        clear_view(scratch);
        return GeneratorStatus::nothing;
    }
    const GeneratorStatus status = fill_raw(raw, edges, area, scratch, stream);
    return status;
}

bool PreparedStrokeOutline::prepare(const SkPath& path, const PreparedStroke& stroke, const float resolution_scale) {
    prepared_ = false;
    outline_ = SkPath();
    if (!stroke.prepared() || !std::isfinite(resolution_scale) || resolution_scale <= 0.0F) return false;
    SkPathBuilder builder;
    const SkMatrix scale = SkMatrix::Scale(resolution_scale, resolution_scale);
    const bool fill = skpathutils::FillPathWithPaint(path, stroke.paint(), &builder, nullptr, scale);
    if (!fill) return false;
    outline_ = builder.detach();
    prepared_ = true;
    return true;
}

bool PreparedStrokeOutline::prepared() const noexcept {
    return prepared_;
}

const SkPath& PreparedStrokeOutline::outline() const& noexcept {
    return outline_;
}

MappedPath device_path(const DeviceMap& map, const PreparedStrokeOutline& stroke, CoverageScratch& scratch) {
    if (!stroke.prepared()) return MappedPath{};
    const MappedPath mapped = device_path(map, stroke.outline(), scratch);
    return mapped;
}

GeneratorStatus stroke_coverage(const DevicePath& outline, const SkIRect& area, CoverageScratch& scratch) {
    const GeneratorStatus status = path_coverage(outline, Edges::antialiased, area, scratch);
    return status;
}

// ---------------------------------------------------------------------------
// Ramps.

bool PreparedRamp::prepare(const SkSpan<const SkColor> colours, const SkSpan<const float> offsets,
                           const GradientSpread spread) {
    prepared_ = false;
    const std::size_t count = colours.size();
    if (count == 0U || (!offsets.empty() && offsets.size() != count) || count > 1024U) return false;
    std::array<double, 1024> positions{};
    for (std::size_t index = 0U; index < count; ++index) {
        double position = 0.0;
        if (offsets.empty()) {
            position = count == 1U ? 0.0 : static_cast<double>(index) / static_cast<double>(count - 1U);
        } else {
            if (!std::isfinite(offsets[index])) return false;
            position = std::clamp(static_cast<double>(offsets[index]), 0.0, 1.0);
        }
        if (index > 0U && position < positions[index - 1U]) return false;
        positions[index] = position;
    }
    const double last = static_cast<double>(ramp_entries - 1U);
    std::size_t segment = 0U;
    for (std::size_t entry = 0U; entry < ramp_entries; ++entry) {
        const double t = static_cast<double>(entry) / last;
        while (segment + 1U < count && positions[segment + 1U] < t) ++segment;
        std::size_t first = segment;
        std::size_t second = std::min(segment + 1U, count - 1U);
        double fraction = 0.0;
        if (t <= positions[0]) {
            first = 0U;
            second = 0U;
        } else if (t >= positions[count - 1U]) {
            first = count - 1U;
            second = count - 1U;
        } else if (positions[second] > positions[first]) {
            fraction = (t - positions[first]) / (positions[second] - positions[first]);
        } else {
            first = second;
        }
        const SkColor from = colours[first];
        const SkColor to = colours[second];
        const double red = static_cast<double>(SkColorGetR(from)) +
                           (static_cast<double>(SkColorGetR(to)) - static_cast<double>(SkColorGetR(from))) * fraction;
        const double green = static_cast<double>(SkColorGetG(from)) +
                             (static_cast<double>(SkColorGetG(to)) - static_cast<double>(SkColorGetG(from))) * fraction;
        const double blue = static_cast<double>(SkColorGetB(from)) +
                            (static_cast<double>(SkColorGetB(to)) - static_cast<double>(SkColorGetB(from))) * fraction;
        const double alpha = static_cast<double>(SkColorGetA(from)) +
                             (static_cast<double>(SkColorGetA(to)) - static_cast<double>(SkColorGetA(from))) * fraction;
        table_[entry] = ramp_word(red, green, blue, alpha);
    }
    spread_ = spread;
    prepared_ = true;
    return true;
}

bool PreparedRamp::prepared() const noexcept {
    return prepared_;
}

GradientSpread PreparedRamp::spread() const noexcept {
    return spread_;
}

const std::array<std::uint32_t, ramp_entries>& PreparedRamp::table() const& noexcept {
    return table_;
}

GeneratorStatus gradient_pixels(const DeviceMap& map, const GradientGeometry& geometry, const PreparedRamp& ramp,
                                const SkIRect& area, PixelScratch& scratch) {
    if (!valid_area(area)) return GeneratorStatus::invalid;
    if (area_pixels(area) > scratch.area_capacity()) return GeneratorStatus::scratch_too_small;
    if (!ramp.prepared() || !finite_map(map) || map.scale_x == 0.0F || map.scale_y == 0.0F ||
        !valid_geometry(geometry)) {
        return GeneratorStatus::invalid;
    }
    std::uint8_t* const pixels = begin_pixels(scratch, area);
    const std::size_t row_bytes = static_cast<std::size_t>(area_width(area)) * 4U;
    // DeviceMap has independent axes. A vertical ramp needs one sample
    // per row, and a horizontal ramp needs one complete row. Keep the
    // general path's exact projection and rounding at the sampled points.
    const LinearGradient* const linear = std::get_if<LinearGradient>(&geometry);
    const bool horizontal = linear != nullptr && (*linear).from.fY == (*linear).to.fY;
    const bool vertical = linear != nullptr && (*linear).from.fX == (*linear).to.fX;
    std::array<double, ramp_chunk> positions;
    std::array<std::int32_t, ramp_chunk> entries;
    const std::int64_t bottom = horizontal ? static_cast<std::int64_t>(area.fTop) + 1 : area.fBottom;
    for (std::int64_t y = area.fTop; y < bottom; ++y) {
        std::uint8_t* const row = pixels + static_cast<std::size_t>(y - area.fTop) * row_bytes;
        if (vertical) {
            const RowPlace place = row_place(map, area.fLeft, y);
            linear_positions(*linear, place, positions.data(), 1U);
            spread_positions(positions.data(), entries.data(), 1U, ramp.spread());
            const std::uint32_t word = entries[0] < 0 ? 0U : ramp.table()[static_cast<std::size_t>(entries[0])];
            for (std::size_t i = 0; i < row_bytes; i += 4U) {
                std::memcpy(row + i, &word, sizeof(word));
            }
            continue;
        }
        for (std::int64_t x = area.fLeft; x < area.fRight; x += static_cast<std::int64_t>(ramp_chunk)) {
            const std::size_t count =
                static_cast<std::size_t>(std::min<std::int64_t>(static_cast<std::int64_t>(ramp_chunk), area.fRight - x));
            const RowPlace place = row_place(map, x, y);
            geometry_positions(geometry, place, positions.data(), count);
            spread_positions(positions.data(), entries.data(), count, ramp.spread());
            ramp_words(entries.data(), row + static_cast<std::size_t>(x - area.fLeft) * 4U, count, ramp.table());
        }
    }
    for (std::int64_t y = bottom; y < area.fBottom; ++y) {
        std::memcpy(pixels + static_cast<std::size_t>(y - area.fTop) * row_bytes, pixels, row_bytes);
    }
    return GeneratorStatus::written;
}

GeneratorStatus shader_pixels(const DeviceMap& map, const PreparedShader& shader, const SkIRect& area,
                              PixelScratch& scratch) {
    if (!valid_area(area)) return GeneratorStatus::invalid;
    if (area_pixels(area) > scratch.area_capacity()) return GeneratorStatus::scratch_too_small;
    if (!shader.prepared() || !finite_map(map) || map.scale_x == 0.0F || map.scale_y == 0.0F) {
        return GeneratorStatus::invalid;
    }
    std::uint8_t* const pixels = begin_pixels(scratch, area);
    const std::size_t row_bytes = static_cast<std::size_t>(area_width(area)) * 4U;
    std::memset(pixels, 0, row_bytes * static_cast<std::size_t>(area_height(area)));
    const KernelTarget target(pixels, row_bytes, static_cast<std::int32_t>(area_width(area)),
                              static_cast<std::int32_t>(area_height(area)));
    // The area's device pixels with the scratch's origin at its top-left; the
    // rectangle drawn is the area mapped back, a pixel wider on each side.
    const DeviceMap shifted = map_post_translated(map, -static_cast<float>(area.fLeft), -static_cast<float>(area.fTop));
    const float left = (-1.0F - shifted.translate_x) / shifted.scale_x;
    const float top = (-1.0F - shifted.translate_y) / shifted.scale_y;
    const float right = (static_cast<float>(area_width(area)) + 1.0F - shifted.translate_x) / shifted.scale_x;
    const float bottom = (static_cast<float>(area_height(area)) + 1.0F - shifted.translate_y) / shifted.scale_y;
    const SkRect rect = SkRect::MakeLTRB(left, top, right, bottom).makeSorted();
    fill_rect_shaded(target, shifted, KernelClip::of_rect(target.bounds()), rect, shader, Edges::hard);
    return GeneratorStatus::written;
}

namespace {
inline void scale_coverage(std::uint8_t* pixels, const std::uint8_t* mask, std::size_t count) noexcept {
    for (std::size_t x = 0; x < count; ++x) {
        const std::uint32_t value = mask[x];
        for (std::size_t channel = 0; channel < 4U; ++channel) {
            std::uint8_t& byte = pixels[4U * x + channel];
            byte = static_cast<std::uint8_t>(blit::rounded_quotient_by_255(byte * value));
        }
    }
}
} // namespace

GeneratorStatus apply_coverage(PixelScratch& scratch, const CoverageView& coverage) {
    const PixelView view = scratch.view();
    if (view.width <= 0 || view.height <= 0) return GeneratorStatus::nothing;
    std::vector<std::uint8_t>& storage = GeneratorAccess::pixels(scratch);
    // Intersect once in scratch coordinates. Only the intersection reads
    // coverage. The scratch owns tight rows and cannot alias the mask.
    const std::int64_t dx = static_cast<std::int64_t>(coverage.left) - view.left;
    const std::int64_t dy = static_cast<std::int64_t>(coverage.top) - view.top;
    const std::int64_t left = std::max<std::int64_t>(0, dx);
    const std::int64_t top = std::max<std::int64_t>(0, dy);
    const std::int64_t right = std::min<std::int64_t>(view.width, dx + coverage.width);
    const std::int64_t bottom = std::min<std::int64_t>(view.height, dy + coverage.height);
    std::uint8_t* const base = storage.data();
    if (left >= right || top >= bottom) {
        std::fill_n(base, view.pixels.size(), std::uint8_t{0});
        return GeneratorStatus::written;
    }
    const std::size_t start = static_cast<std::size_t>(left) * 4U;
    const std::size_t end = static_cast<std::size_t>(right) * 4U;
    const std::size_t count = static_cast<std::size_t>(right - left);
    std::fill_n(base, static_cast<std::size_t>(top) * view.row_bytes, std::uint8_t{0});
    for (std::int64_t y = top; y < bottom; ++y) {
        std::uint8_t* const line = base + static_cast<std::size_t>(y) * view.row_bytes;
        const std::uint8_t* const mask = coverage.pixels.data() +
            static_cast<std::size_t>(y - dy) * coverage.row_bytes + static_cast<std::size_t>(left - dx);
        std::fill_n(line, start, std::uint8_t{0});
        std::fill(line + end, line + view.row_bytes, std::uint8_t{0});
        std::uint8_t* const pixels = line + start;
        // Most shape interiors leave the gradient untouched. Classify
        // complete 32-byte spans without reading any row padding.
        constexpr std::size_t block = 32U;
        std::size_t x = 0;
        for (; x + block <= count; x += block) {
            std::array<std::uint64_t, 4> lanes;
            std::memcpy(lanes.data(), mask + x, block);
            if ((lanes[0] & lanes[1] & lanes[2] & lanes[3]) == UINT64_MAX) { continue; }
            if ((lanes[0] | lanes[1] | lanes[2] | lanes[3]) == 0U) {
                std::memset(pixels + x * 4U, 0, block * 4U);
                continue;
            }
            scale_coverage(pixels + x * 4U, mask + x, block);
        }
        scale_coverage(pixels + x * 4U, mask + x, count - x);
    }
    std::fill(base + static_cast<std::size_t>(bottom) * view.row_bytes,
              base + view.pixels.size(), std::uint8_t{0});
    return GeneratorStatus::written;
}

// ---------------------------------------------------------------------------
// Blur.

std::optional<std::int32_t> blur_margin(const float sigma) noexcept {
    if (!std::isfinite(sigma) || sigma > 1000.0F) return std::nullopt;
    if (sigma <= 0.0F) return 0;
    const std::int32_t size = box_size(sigma);
    if (size < 1) return 0;
    const std::int32_t margin = (3 * size) / 2;
    return margin;
}

GeneratorStatus blur_coverage(const CoverageView& source, const float sigma, BlurScratch& scratch) {
    const std::optional<std::int32_t> margin = blur_margin(sigma);
    if (!margin.has_value() || source.width < 0 || source.height < 0) return GeneratorStatus::invalid;
    if (source.width == 0 || source.height == 0) {
        GeneratorAccess::set_view(scratch, CoverageView{});
        return GeneratorStatus::nothing;
    }
    const std::size_t source_row_pixels = static_cast<std::size_t>(source.width);
    if (source.row_bytes < source_row_pixels ||
        source.pixels.size() < (static_cast<std::size_t>(source.height) - 1U) * source.row_bytes + source_row_pixels) {
        return GeneratorStatus::invalid;
    }
    const std::int64_t width = static_cast<std::int64_t>(source.width) + 2 * static_cast<std::int64_t>(*margin);
    const std::int64_t height = static_cast<std::int64_t>(source.height) + 2 * static_cast<std::int64_t>(*margin);
    const std::int64_t longest = std::max(width, height);
    const std::int64_t left = static_cast<std::int64_t>(source.left) - *margin;
    const std::int64_t top = static_cast<std::int64_t>(source.top) - *margin;
    if (longest > static_cast<std::int64_t>(INT32_MAX) || left < INT32_MIN || top < INT32_MIN) {
        return GeneratorStatus::invalid;
    }
    if (longest > scratch.side_capacity() ||
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) > scratch.area_capacity()) {
        return GeneratorStatus::scratch_too_small;
    }
    std::uint8_t* const result = GeneratorAccess::result(scratch).data();
    std::uint8_t* const line = GeneratorAccess::line(scratch).data();
    std::uint8_t* const spare = GeneratorAccess::spare(scratch).data();
    std::uint32_t* const sums = GeneratorAccess::sums(scratch).data();
    const std::size_t stride = static_cast<std::size_t>(width);
    const std::size_t count = stride * static_cast<std::size_t>(height);
    const std::int32_t size = sigma > 0.0F ? box_size(sigma) : 0;
    const std::int32_t length_x = static_cast<std::int32_t>(width);
    const std::int32_t length_y = static_cast<std::int32_t>(height);
    const std::size_t pad = static_cast<std::size_t>(*margin);
    const std::size_t edge = pad * stride;
    std::fill_n(result, edge, std::uint8_t{0});
    std::fill_n(result + count - edge, edge, std::uint8_t{0});
    // A one-sample box is identity in both axes, but keeps its margin.
    if (size <= 1) {
        for (std::int32_t y = 0; y < source.height; ++y) {
            std::uint8_t* const dest = result + edge + static_cast<std::size_t>(y) * stride;
            std::fill_n(dest, pad, std::uint8_t{0});
            std::memcpy(dest + pad, source.pixels.data() + static_cast<std::size_t>(y) * source.row_bytes,
                        source_row_pixels);
            std::fill_n(dest + pad + source_row_pixels, pad, std::uint8_t{0});
        }
    } else {
        const BoxWindow box(size);
        const BoxWindow last(size | 1);
        for (std::int32_t y = 0; y < source.height; ++y) {
            const std::uint8_t* const from = source.pixels.data() + static_cast<std::size_t>(y) * source.row_bytes;
            std::fill_n(line, pad, std::uint8_t{0});
            std::memcpy(line + pad, from, source_row_pixels);
            std::fill_n(line + pad + source_row_pixels, pad, std::uint8_t{0});
            three_boxes(line, result + edge + static_cast<std::size_t>(y) * stride, sums, length_x, box, last);
        }
        for (std::size_t column = 0; column < stride; ++column) {
            for (std::size_t row = 0; row < static_cast<std::size_t>(length_y); ++row) {
                line[row] = result[row * stride + column];
            }
            three_boxes(line, spare, sums, length_y, box, last);
            for (std::size_t row = 0; row < static_cast<std::size_t>(length_y); ++row) {
                result[row * stride + column] = spare[row];
            }
        }
    }
    CoverageView view{};
    view.pixels = std::span<const std::uint8_t>(result, count);
    view.row_bytes = stride;
    view.width = length_x;
    view.height = length_y;
    view.left = static_cast<std::int32_t>(left);
    view.top = static_cast<std::int32_t>(top);
    GeneratorAccess::set_view(scratch, view);
    return GeneratorStatus::written;
}

// ---------------------------------------------------------------------------
// Glyphs.

GlyphOrigin glyph_origin(const double device_x, const double device_y) noexcept {
    GlyphOrigin origin{};
    const std::int64_t fixed_x = std::llround(device_x * 64.0);
    origin.pixel_x = floor_div_64(fixed_x);
    origin.phase_x = static_cast<std::int32_t>(fixed_x - origin.pixel_x * 64);
    origin.pixel_y = std::llround(device_y);
    return origin;
}

GeneratorStatus glyph_coverage(const SkSpan<const GlyphMask> glyphs, const std::optional<SkIRect>& window,
                               CoverageScratch& scratch, std::uint32_t& outside_glyphs) {
    outside_glyphs = 0U;
    for (const GlyphMask& glyph : glyphs) {
        if (!valid_glyph(glyph)) return GeneratorStatus::invalid;
    }
    SkIRect bounds = SkIRect::MakeEmpty();
    for (const GlyphMask& glyph : glyphs) {
        if (glyph.width == 0 || glyph.height == 0) continue;
        const SkIRect placed = glyph_bounds(glyph);
        if (window.has_value() && !SkIRect::Intersects(placed, *window)) {
            outside_glyphs += 1U;
            continue;
        }
        bounds.join(placed);
    }
    if (window.has_value() && !bounds.intersect(*window)) bounds = SkIRect::MakeEmpty();
    if (bounds.isEmpty()) {
        clear_view(scratch);
        return GeneratorStatus::nothing;
    }
    if (area_width(bounds) > maximum_generator_side || area_height(bounds) > maximum_generator_side ||
        area_pixels(bounds) > scratch.area_capacity()) {
        return GeneratorStatus::scratch_too_small;
    }
    std::uint8_t* const rows = begin_coverage(scratch, bounds);
    const std::size_t stride = static_cast<std::size_t>(area_width(bounds));
    for (const GlyphMask& glyph : glyphs) {
        if (glyph.width == 0 || glyph.height == 0) continue;
        SkIRect placed = glyph_bounds(glyph);
        if (!placed.intersect(bounds)) continue;
        for (std::int32_t y = placed.fTop; y < placed.fBottom; ++y) {
            const std::uint8_t* const source = glyph.pixels.data() +
                                               static_cast<std::size_t>(y - glyph.top) * glyph.row_bytes +
                                               static_cast<std::size_t>(placed.fLeft - glyph.left);
            std::uint8_t* const target = rows + static_cast<std::size_t>(y - bounds.fTop) * stride +
                                         static_cast<std::size_t>(placed.fLeft - bounds.fLeft);
            const std::int32_t width = placed.width();
            for (std::int32_t column = 0; column < width; ++column) {
                target[column] = combined(target[column], source[column]);
            }
        }
    }
    return GeneratorStatus::written;
}

}  // namespace stx_skia::kernels
