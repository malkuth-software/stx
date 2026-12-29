// stx_skia's generators (include/stx_skia/generator_kernels.hpp) against what
// they stand in for. Shapes: the coverage a raster canvas writes for the same
// shape under the same matrix and a clip to the generator's area, drawn in
// opaque white onto transparent pixels so the alpha channel is the coverage
// (within 1: the canvas blends a second reach of a pixel with its own
// rounding). Ramps: the ramp entry a straightforward per-pixel derivation
// picks, exactly, and the canvas's gradient shaders within 3 per channel.
// Rounded rectangles and rings on whole pixels: the outline scan converted
// whole, exactly. Blur: a direct per-pixel box sum, exactly. Glyphs: GUI.Forms' in-order
// combine, exactly. Every generator is also run on two threads at once, each
// with its own scratch, and both must equal the single-thread result.

#include "stx_skia/generator_kernels.hpp"

#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkGraphics.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkSurface.h"
#include "include/effects/SkGradient.h"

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
#include <thread>
#include <variant>
#include <vector>
#include <stxlib/math.hpp>

namespace kernels = stx_skia::kernels;
namespace blit = stx_skia::blit;

namespace {

constexpr std::int32_t surface_width = 72;
constexpr std::int32_t surface_height = 56;
constexpr std::size_t surface_row_bytes = static_cast<std::size_t>(surface_width) * 4U;
constexpr std::size_t cases_per_generator = 320U;
// Every fourth case also runs on two threads.
constexpr std::size_t thread_case_stride = 4U;

constexpr std::array<float, 4> device_scales{1.0F, 1.5F, 2.0F, 3.0F};

float uniform(corpus::Sequence& sequence, const float low, const float high) {
    const float unit = static_cast<float>(sequence.next() >> 8U) / 16777216.0F;
    const float value = low + (high - low) * unit;
    return value;
}

SkColor random_color(corpus::Sequence& sequence) {
    const std::uint32_t alpha = sequence.pick(3U) == 0U ? 255U : static_cast<std::uint32_t>(sequence.pick(256U));
    const std::uint32_t red = static_cast<std::uint32_t>(sequence.pick(256U));
    const std::uint32_t green = static_cast<std::uint32_t>(sequence.pick(256U));
    const std::uint32_t blue = static_cast<std::uint32_t>(sequence.pick(256U));
    const SkColor color = SkColorSetARGB(alpha, red, green, blue);
    return color;
}

// A device scale and a subpixel translation; mirrored in y when asked.
kernels::DeviceMap random_map(corpus::Sequence& sequence, const bool may_mirror) {
    kernels::DeviceMap map{};
    const float scale = device_scales[sequence.pick(device_scales.size())];
    map.scale_x = scale;
    map.scale_y = scale;
    map.translate_x = uniform(sequence, -8.0F, 16.0F);
    map.translate_y = uniform(sequence, -8.0F, 16.0F);
    if (may_mirror && sequence.pick(4U) == 0U) {
        map.scale_y = -scale;
        map.translate_y = static_cast<float>(surface_height) + uniform(sequence, -8.0F, 8.0F);
    }
    return map;
}

// A generator's area inside the surface.
SkIRect random_area(corpus::Sequence& sequence) {
    const std::int32_t left = static_cast<std::int32_t>(sequence.pick(static_cast<std::size_t>(surface_width - 1)));
    const std::int32_t top = static_cast<std::int32_t>(sequence.pick(static_cast<std::size_t>(surface_height - 1)));
    const std::int32_t width = 1 + static_cast<std::int32_t>(sequence.pick(static_cast<std::size_t>(surface_width - left)));
    const std::int32_t height =
        1 + static_cast<std::int32_t>(sequence.pick(static_cast<std::size_t>(surface_height - top)));
    const SkIRect area = SkIRect::MakeXYWH(left, top, width, height);
    return area;
}

// A rectangle chosen in device pixels (from under a pixel to past the
// surface), returned in the map's local coordinates.
SkRect local_rect(corpus::Sequence& sequence, const kernels::DeviceMap& map) {
    const float left = uniform(sequence, -6.0F, static_cast<float>(surface_width));
    const float top = uniform(sequence, -6.0F, static_cast<float>(surface_height));
    float width = uniform(sequence, 0.4F, static_cast<float>(surface_width) * 0.8F);
    float height = uniform(sequence, 0.4F, static_cast<float>(surface_height) * 0.8F);
    if (sequence.pick(5U) == 0U) width = uniform(sequence, 0.4F, 1.5F);
    if (sequence.pick(5U) == 0U) height = uniform(sequence, 0.4F, 1.5F);
    const SkRect device = SkRect::MakeXYWH(left, top, width, height);
    const SkRect local = SkRect::MakeLTRB((device.left() - map.translate_x) / map.scale_x,
                                          (device.top() - map.translate_y) / map.scale_y,
                                          (device.right() - map.translate_x) / map.scale_x,
                                          (device.bottom() - map.translate_y) / map.scale_y)
                             .makeSorted();
    return local;
}

float smaller_scale(const kernels::DeviceMap& map) {
    const float scale = std::min(std::abs(map.scale_x), std::abs(map.scale_y));
    return scale;
}

std::size_t area_size(const SkIRect& area) {
    const std::size_t size = static_cast<std::size_t>(area.width()) * static_cast<std::size_t>(area.height());
    return size;
}

// ---------------------------------------------------------------------------
// The canvas side: a surface the size of the test surface, transparent,
// clipped to the area, with the map as its matrix.

struct Canvas final {
    std::vector<std::uint8_t> pixels;
    sk_sp<SkSurface> surface;
};

SkImageInfo surface_info() {
    const SkImageInfo info = SkImageInfo::Make(surface_width, surface_height, kBGRA_8888_SkColorType,
                                               kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    return info;
}

Canvas make_canvas(const kernels::DeviceMap& map, const SkIRect& area) {
    Canvas made{};
    made.pixels.assign(surface_row_bytes * static_cast<std::size_t>(surface_height), std::uint8_t{0U});
    made.surface = SkSurfaces::WrapPixels(surface_info(), made.pixels.data(), surface_row_bytes);
    SkCanvas& canvas = *(*made.surface).getCanvas();
    canvas.clipRect(SkRect::Make(area));
    canvas.concat(kernels::map_matrix(map));
    return made;
}

SkCanvas& canvas_of(Canvas& made) {
    SkCanvas& canvas = *(*made.surface).getCanvas();
    return canvas;
}

SkPaint white_paint(const bool antialias) {
    SkPaint paint;
    paint.setColor(SK_ColorWHITE);
    paint.setAntiAlias(antialias);
    return paint;
}

std::uint32_t canvas_alpha(const Canvas& made, const std::int32_t x, const std::int32_t y) {
    const std::size_t at = static_cast<std::size_t>(y) * surface_row_bytes + static_cast<std::size_t>(x) * 4U + 3U;
    return made.pixels[at];
}

std::uint32_t view_coverage(const kernels::CoverageView& view, const std::int32_t x, const std::int32_t y) {
    const std::int64_t column = static_cast<std::int64_t>(x) - view.left;
    const std::int64_t row = static_cast<std::int64_t>(y) - view.top;
    if (column < 0 || row < 0 || column >= view.width || row >= view.height) return 0U;
    const std::uint32_t value =
        view.pixels[static_cast<std::size_t>(row) * view.row_bytes + static_cast<std::size_t>(column)];
    return value;
}

std::uint32_t difference(const std::uint32_t a, const std::uint32_t b) {
    const std::uint32_t apart = a > b ? a - b : b - a;
    return apart;
}

// The generator's coverage over its area against the canvas's alpha there.
// Whether every whole run the view names (CoverageView::full) lies in it, in
// row order, and holds 255 at every pixel: the blitters take those pixels as
// covered without reading them.
bool whole_runs_hold(const char* name, const std::size_t index, const kernels::CoverageView& view) {
    std::int64_t previous_row = std::numeric_limits<std::int64_t>::min();
    for (const blit::CoverageSpan& run : view.full) {
        const bool inside = run.y >= view.top && run.y < static_cast<std::int64_t>(view.top) + view.height &&
                            run.left >= view.left && run.right <= static_cast<std::int64_t>(view.left) + view.width &&
                            run.left < run.right;
        if (!inside || run.y < previous_row) {
            std::printf("%s case %zu: whole run (%lld, %lld..%lld) outside the view or out of row order\n", name, index,
                        static_cast<long long>(run.y), static_cast<long long>(run.left),
                        static_cast<long long>(run.right));
            return false;
        }
        previous_row = run.y;
        for (std::int64_t x = run.left; x < run.right; ++x) {
            if (view_coverage(view, static_cast<std::int32_t>(x), static_cast<std::int32_t>(run.y)) != 255U) {
                std::printf("%s case %zu: whole run (%lld, %lld..%lld) holds %u at %lld\n", name, index,
                            static_cast<long long>(run.y), static_cast<long long>(run.left),
                            static_cast<long long>(run.right),
                            view_coverage(view, static_cast<std::int32_t>(x), static_cast<std::int32_t>(run.y)),
                            static_cast<long long>(x));
                return false;
            }
        }
    }
    return true;
}

bool same_coverage(const char* name, const std::size_t index, const kernels::GeneratorStatus status,
                   const kernels::CoverageView& view, const SkIRect& area, const Canvas& made,
                   const std::uint32_t tolerance) {
    if (status != kernels::GeneratorStatus::written && status != kernels::GeneratorStatus::nothing) {
        std::printf("%s case %zu: refused (status %d)\n", name, index, static_cast<int>(status));
        return false;
    }
    if (status == kernels::GeneratorStatus::written &&
        (view.left != area.fLeft || view.top != area.fTop || view.width != area.width() ||
         view.height != area.height())) {
        std::printf("%s case %zu: the view is not the area\n", name, index);
        return false;
    }
    if (status == kernels::GeneratorStatus::written && !whole_runs_hold(name, index, view)) return false;
    for (std::int32_t y = area.fTop; y < area.fBottom; ++y) {
        for (std::int32_t x = area.fLeft; x < area.fRight; ++x) {
            const std::uint32_t expected = canvas_alpha(made, x, y);
            const std::uint32_t found = status == kernels::GeneratorStatus::written ? view_coverage(view, x, y) : 0U;
            if (difference(expected, found) > tolerance) {
                std::printf("%s case %zu: pixel (%d, %d) area (%d, %d, %d, %d): canvas %u, generator %u\n", name,
                            index, x, y, area.fLeft, area.fTop, area.fRight, area.fBottom, expected, found);
                return false;
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Two threads, separate scratch.

// A view's place and bytes, row by row without padding.
std::vector<std::uint8_t> packed(const std::span<const std::uint8_t> pixels, const std::size_t row_bytes,
                                 const std::int32_t width, const std::int32_t height, const std::int32_t left,
                                 const std::int32_t top, const std::size_t pixel_bytes) {
    std::vector<std::uint8_t> bytes;
    const std::array<std::int32_t, 4> place{left, top, width, height};
    bytes.resize(sizeof(place));
    std::memcpy(bytes.data(), place.data(), sizeof(place));
    if (width <= 0 || height <= 0) return bytes;
    const std::size_t row_length = static_cast<std::size_t>(width) * pixel_bytes;
    for (std::int32_t row = 0; row < height; ++row) {
        const std::uint8_t* const from = pixels.data() + static_cast<std::size_t>(row) * row_bytes;
        bytes.insert(bytes.end(), from, from + row_length);
    }
    return bytes;
}

std::vector<std::uint8_t> packed_view(const kernels::CoverageView& view) {
    return packed(view.pixels, view.row_bytes, view.width, view.height, view.left, view.top, 1U);
}

std::vector<std::uint8_t> packed_view(const kernels::PixelView& view) {
    return packed(view.pixels, view.row_bytes, view.width, view.height, view.left, view.top, 4U);
}

template <typename Job>
void run_job(const Job* job, typename Job::Scratch* scratch, kernels::GeneratorStatus* status) {
    *status = (*job).run(*scratch);
}

// The job on two threads at once, each with a scratch of its own, against
// the single-thread status and bytes.
template <typename Job>
bool same_on_two_threads(const char* name, const std::size_t index, const Job& job,
                         const kernels::GeneratorStatus single_status, const std::vector<std::uint8_t>& single) {
    if (index % thread_case_stride != 0U) return true;
    typename Job::Scratch first;
    typename Job::Scratch second;
    job.reserve(first);
    job.reserve(second);
    kernels::GeneratorStatus first_status = kernels::GeneratorStatus::invalid;
    kernels::GeneratorStatus second_status = kernels::GeneratorStatus::invalid;
    std::thread one(&run_job<Job>, &job, &first, &first_status);
    std::thread two(&run_job<Job>, &job, &second, &second_status);
    one.join();
    two.join();
    const bool same = first_status == single_status && second_status == single_status &&
                      packed_view(first.view()) == single && packed_view(second.view()) == single;
    if (!same) std::printf("%s case %zu: two threads differ from one\n", name, index);
    return same;
}

// The jobs: one generator call each, with what its scratch needs.

struct RRectJob final {
    using Scratch = kernels::CoverageScratch;
    kernels::DeviceMap map{};
    SkRRect rrect{};
    kernels::Edges edges{kernels::Edges::antialiased};
    SkIRect area{};
    void reserve(Scratch& scratch) const { scratch.reserve(area_size(area), 0U); }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        return kernels::rrect_coverage(map, rrect, edges, area, scratch);
    }
    kernels::GeneratorStatus stream(Scratch& scratch, blit::CoverageStream& into) const {
        return kernels::rrect_coverage(map, rrect, edges, area, scratch, &into);
    }
};

struct DRRectJob final {
    using Scratch = kernels::CoverageScratch;
    kernels::DeviceMap map{};
    SkRRect outer{};
    SkRRect inner{};
    SkIRect area{};
    void reserve(Scratch& scratch) const { scratch.reserve(area_size(area), 0U); }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        return kernels::drrect_coverage(map, outer, inner, area, scratch);
    }
    kernels::GeneratorStatus stream(Scratch& scratch, blit::CoverageStream& into) const {
        return kernels::drrect_coverage(map, outer, inner, area, scratch, &into);
    }
};

struct StrokeRRectJob final {
    using Scratch = kernels::CoverageScratch;
    kernels::DeviceMap map{};
    SkRRect rrect{};
    float width{};
    SkIRect area{};
    void reserve(Scratch& scratch) const { scratch.reserve(area_size(area), 0U); }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        return kernels::stroke_rrect_coverage(map, rrect, width, area, scratch);
    }
    kernels::GeneratorStatus stream(Scratch& scratch, blit::CoverageStream& into) const {
        return kernels::stroke_rrect_coverage(map, rrect, width, area, scratch, &into);
    }
};

struct LineJob final {
    using Scratch = kernels::CoverageScratch;
    kernels::DeviceMap map{};
    SkPoint from{};
    SkPoint to{};
    float width{};
    SkPaint::Cap cap{SkPaint::kButt_Cap};
    SkIRect area{};
    void reserve(Scratch& scratch) const { scratch.reserve(area_size(area), 0U); }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        return kernels::line_coverage(map, from, to, width, cap, area, scratch);
    }
    kernels::GeneratorStatus stream(Scratch& scratch, blit::CoverageStream& into) const {
        return kernels::line_coverage(map, from, to, width, cap, area, scratch, &into);
    }
};

struct PathJob final {
    using Scratch = kernels::CoverageScratch;
    kernels::DeviceMap map{};
    const SkPath* path{};
    kernels::Edges edges{kernels::Edges::antialiased};
    SkIRect area{};
    void reserve(Scratch& scratch) const {
        scratch.reserve(area_size(area), static_cast<std::size_t>((*path).countPoints()));
    }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        const kernels::MappedPath device = kernels::device_path(map, *path, scratch);
        if (device.status != kernels::GeneratorStatus::written) return device.status;
        return kernels::path_coverage(device.path, edges, area, scratch);
    }
    kernels::GeneratorStatus stream(Scratch& scratch, blit::CoverageStream& into) const {
        const kernels::MappedPath device = kernels::device_path(map, *path, scratch);
        if (device.status != kernels::GeneratorStatus::written) return device.status;
        return kernels::path_coverage(device.path, edges, area, scratch, &into);
    }
};

struct StrokeJob final {
    using Scratch = kernels::CoverageScratch;
    kernels::DeviceMap map{};
    const kernels::PreparedStrokeOutline* stroke{};
    SkIRect area{};
    void reserve(Scratch& scratch) const {
        scratch.reserve(area_size(area), static_cast<std::size_t>((*stroke).outline().countPoints()));
    }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        const kernels::MappedPath device = kernels::device_path(map, *stroke, scratch);
        if (device.status != kernels::GeneratorStatus::written) return device.status;
        return kernels::stroke_coverage(device.path, area, scratch);
    }
};

struct GradientJob final {
    using Scratch = kernels::PixelScratch;
    kernels::DeviceMap map{};
    kernels::GradientGeometry geometry{};
    const kernels::PreparedRamp* ramp{};
    SkIRect area{};
    void reserve(Scratch& scratch) const { scratch.reserve(area_size(area)); }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        return kernels::gradient_pixels(map, geometry, *ramp, area, scratch);
    }
};

struct ShaderJob final {
    using Scratch = kernels::PixelScratch;
    kernels::DeviceMap map{};
    const kernels::PreparedShader* shader{};
    SkIRect area{};
    void reserve(Scratch& scratch) const { scratch.reserve(area_size(area)); }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        return kernels::shader_pixels(map, *shader, area, scratch);
    }
};

// A ramp limited to a shape: the gradient, then the coverage applied.
struct MaskedGradientJob final {
    using Scratch = kernels::PixelScratch;
    GradientJob gradient{};
    kernels::CoverageView coverage{};
    void reserve(Scratch& scratch) const { gradient.reserve(scratch); }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        const kernels::GeneratorStatus made = gradient.run(scratch);
        if (made != kernels::GeneratorStatus::written) return made;
        return kernels::apply_coverage(scratch, coverage);
    }
};

struct BlurJob final {
    using Scratch = kernels::BlurScratch;
    kernels::CoverageView source{};
    float sigma{};
    void reserve(Scratch& scratch) const {
        const std::int32_t margin = kernels::blur_margin(sigma).value_or(0);
        const std::int32_t width = source.width + 2 * margin;
        const std::int32_t height = source.height + 2 * margin;
        scratch.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), std::max(width, height));
    }
    kernels::GeneratorStatus run(Scratch& scratch) const { return kernels::blur_coverage(source, sigma, scratch); }
};

struct GlyphJob final {
    using Scratch = kernels::CoverageScratch;
    SkSpan<const kernels::GlyphMask> glyphs{};
    std::optional<SkIRect> window{};
    void reserve(Scratch& scratch) const { scratch.reserve(128U * 128U, 0U); }
    kernels::GeneratorStatus run(Scratch& scratch) const {
        std::uint32_t outside = 0U;
        return kernels::glyph_coverage(glyphs, window, scratch, outside);
    }
};

// One run with its own scratch, then the two-thread run against it.
template <typename Job>
struct Single final {
    typename Job::Scratch scratch;
    kernels::GeneratorStatus status{kernels::GeneratorStatus::invalid};
};

template <typename Job>
void run_single(const Job& job, Single<Job>& single) {
    job.reserve(single.scratch);
    single.status = job.run(single.scratch);
}

template <typename Job>
bool threads_agree(const char* name, const std::size_t index, const Job& job, const Single<Job>& single) {
    const bool same = same_on_two_threads(name, index, job, single.status, packed_view(single.scratch.view()));
    return same;
}

// ---------------------------------------------------------------------------
// Shapes.

SkRRect random_rrect(corpus::Sequence& sequence, const SkRect& rect) {
    const float half = std::min(rect.width(), rect.height()) * 0.5F;
    const std::uint32_t kind = static_cast<std::uint32_t>(sequence.pick(4U));
    if (kind == 0U) return SkRRect::MakeOval(rect);
    if (kind == 1U) {
        const float r = std::max(half * 0.25F, uniform(sequence, 0.0F, half));
        return SkRRect::MakeRectXY(rect, r, r);
    }
    const float corner_a_x = uniform(sequence, 0.1F, half);
    const float corner_a_y = uniform(sequence, 0.1F, half);
    const SkVector corner_a = SkVector::Make(corner_a_x, corner_a_y);
    const float corner_b_x = uniform(sequence, 0.1F, half);
    const float corner_b_y = uniform(sequence, 0.1F, half);
    const SkVector corner_b = SkVector::Make(corner_b_x, corner_b_y);
    const std::array<SkVector, 4> radii{corner_a, corner_b, corner_a, corner_b};
    SkRRect rrect;
    rrect.setRectRadii(rect, radii.data());
    return rrect;
}

void draw_drrect(SkCanvas& canvas, const SkRRect& outer, const SkRRect& inner) {
    const SkPaint paint = white_paint(true);
    if (inner.isEmpty()) {
        canvas.drawRRect(outer, paint);
    } else {
        canvas.drawDRRect(outer, inner, paint);
    }
}

// ---------------------------------------------------------------------------
// The stream: a generation handed to blit::CoverageStream reach by reach is,
// byte for byte, its coverage plane blended by blend_coverage (with the
// plane's whole runs), over a random background, colour and clip (none, a
// rectangle at fractions, a rounded rectangle, a mask), on an opaque target
// and not. This holds only while the converter reaches no pixel twice.

constexpr std::uint32_t stream_side = 80U;

template <typename Job>
bool stream_is_the_plane(const char* name, const std::size_t index, corpus::Sequence& sequence, const Job& job,
                         const Single<Job>& single) {
    std::vector<std::uint8_t> background(stream_side * stream_side * 4U);
    for (std::uint8_t& byte : background) byte = static_cast<std::uint8_t>(sequence.pick(256U));
    const bool opaque = sequence.pick(3U) == 0U;
    if (opaque) {
        for (std::size_t at = 3U; at < background.size(); at += 4U) background[at] = 255U;
    }
    std::vector<std::uint8_t> planed = background;
    std::vector<std::uint8_t> streamed = background;
    blit::StraightColour colour{};
    colour.red = static_cast<std::uint8_t>(sequence.pick(256U));
    colour.green = static_cast<std::uint8_t>(sequence.pick(256U));
    colour.blue = static_cast<std::uint8_t>(sequence.pick(256U));
    colour.alpha = static_cast<std::uint8_t>(sequence.pick(3U) == 0U ? 255U : sequence.pick(256U));
    blit::ClipShape shape{};
    std::vector<std::uint16_t> mask;
    const std::size_t kind = sequence.pick(4U);
    shape.rect = blit::ClipArea{0.0, 0.0, static_cast<double>(stream_side), static_cast<double>(stream_side)};
    if (kind != 0U) {
        const double whole_x = static_cast<double>(sequence.pick(40U));
        const double x = whole_x + static_cast<double>(sequence.pick(256U)) / 256.0;
        const double whole_y = static_cast<double>(sequence.pick(40U));
        const double y = whole_y + static_cast<double>(sequence.pick(256U)) / 256.0;
        const double whole_width = static_cast<double>(sequence.pick(60U));
        const double width = 4.0 + whole_width + static_cast<double>(sequence.pick(256U)) / 256.0;
        const double whole_height = static_cast<double>(sequence.pick(60U));
        const double height = 4.0 + whole_height + static_cast<double>(sequence.pick(256U)) / 256.0;
        shape.rect = blit::ClipArea{x, y, width, height};
        if (kind == 2U) {
            shape.rounded = blit::RoundedClipArea{shape.rect, static_cast<double>(sequence.pick(20U))};
        }
    }
    if (kind == 3U) {
        mask.resize(static_cast<std::size_t>(stream_side) * stream_side);
        for (std::uint16_t& entry : mask) {
            const std::size_t pick = sequence.pick(4U);
            entry = static_cast<std::uint16_t>(pick == 0U ? 0U : (pick == 1U ? sequence.pick(257U) : 256U));
        }
        shape.mask = blit::CoverageClipView{std::span<const std::uint16_t>(mask.data(), mask.size()), stream_side,
                                            stream_side, 0, 0};
    }
    const std::optional<blit::BlitClip> clip = blit::clip_of_shape(shape);
    if (!clip.has_value()) {
        std::printf("%s case %zu: the stream's clip was refused\n", name, index);
        return false;
    }
    blit::BlitTarget planed_target{planed.data(), stream_side * 4U, stream_side, stream_side, opaque};
    blit::BlitTarget streamed_target{streamed.data(), stream_side * 4U, stream_side, stream_side, opaque};
    if (single.status == kernels::GeneratorStatus::written) {
        const kernels::CoverageView view = single.scratch.view();
        blit::CoverageRow row{};
        row.coverage = kernels::coverage_source(view);
        row.colour = colour;
        row.full = view.full;
        if (blit::blend_coverage(planed_target, *clip, std::span<const blit::CoverageRow>(&row, 1U)) !=
            blit::BlitStatus::success) {
            std::printf("%s case %zu: the plane's blend was refused\n", name, index);
            return false;
        }
    }
    kernels::CoverageScratch scratch;
    job.reserve(scratch);
    blit::CoverageStream stream;
    const blit::PixelRect area{job.area.fLeft, job.area.fTop, job.area.fRight, job.area.fBottom};
    if (!stream.begin(streamed_target, *clip, colour, blit::CoverageMode::source_over, area)) {
        std::printf("%s case %zu: the stream did not begin\n", name, index);
        return false;
    }
    const kernels::GeneratorStatus status = job.stream(scratch, stream);
    if (status != single.status) {
        std::printf("%s case %zu: stream status %d, plane %d\n", name, index, static_cast<int>(status),
                    static_cast<int>(single.status));
        return false;
    }
    for (std::size_t at = 0U; at < planed.size(); ++at) {
        if (planed[at] != streamed[at]) {
            const std::size_t pixel = at / 4U;
            std::printf("%s case %zu: stream byte %u, plane %u at (%zu, %zu) channel %zu\n", name, index,
                        static_cast<unsigned>(streamed[at]), static_cast<unsigned>(planed[at]), pixel % stream_side,
                        pixel / stream_side, at % 4U);
            return false;
        }
    }
    return true;
}

bool check_rrect(corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        RRectJob job{};
        job.map = random_map(sequence, false);
        job.area = random_area(sequence);
        job.rrect = random_rrect(sequence, local_rect(sequence, job.map));
        job.edges = sequence.pick(4U) == 0U ? kernels::Edges::hard : kernels::Edges::antialiased;
        Canvas made = make_canvas(job.map, job.area);
        canvas_of(made).drawRRect(job.rrect, white_paint(job.edges == kernels::Edges::antialiased));
        Single<RRectJob> single;
        run_single(job, single);
        if (!same_coverage("rrect_coverage", index, single.status, single.scratch.view(), job.area, made, 1U)) {
            return false;
        }
        if (!threads_agree("rrect_coverage", index, job, single)) return false;
        if (!stream_is_the_plane("rrect_coverage stream", index, sequence, job, single)) return false;
    }
    return true;
}

bool check_drrect(corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        DRRectJob job{};
        job.map = random_map(sequence, false);
        job.area = random_area(sequence);
        const SkRect rect = local_rect(sequence, job.map);
        const float half = std::min(rect.width(), rect.height()) * 0.5F;
        const float radius = uniform(sequence, 0.1F, std::max(0.1F, half));
        job.outer = SkRRect::MakeRectXY(rect, radius, radius);
        const float inset = uniform(sequence, 0.3F, 6.0F) / smaller_scale(job.map);
        const SkRect inner_rect = rect.makeInset(inset, inset);
        const float inner_radius = std::max(0.0F, radius - inset);
        job.inner = inner_rect.isEmpty() ? SkRRect() : SkRRect::MakeRectXY(inner_rect, inner_radius, inner_radius);
        Canvas made = make_canvas(job.map, job.area);
        draw_drrect(canvas_of(made), job.outer, job.inner);
        Single<DRRectJob> single;
        run_single(job, single);
        if (!same_coverage("drrect_coverage", index, single.status, single.scratch.view(), job.area, made, 1U)) {
            return false;
        }
        if (!threads_agree("drrect_coverage", index, job, single)) return false;
        if (!stream_is_the_plane("drrect_coverage stream", index, sequence, job, single)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Rounded rectangles and rings on whole pixels, where the generators write
// the rows clear of the corners as runs and scan convert only the corner
// rows: byte for byte the coverage path_coverage writes for the same outline
// scan converted whole (the outline SkPathBuilder makes of the same rounded
// rectangles, the inner one counterclockwise).

// A whole-pixel radius, a half one, a fractional one or none, at most `limit`.
float whole_rows_radius(corpus::Sequence& sequence, const float limit) {
    float radius = 0.0F;
    switch (sequence.pick(4U)) {
    case 0U: radius = static_cast<float>(sequence.pick(12U)); break;
    case 1U: radius = static_cast<float>(sequence.pick(24U)) * 0.5F; break;
    case 2U: radius = uniform(sequence, 0.0F, 14.0F); break;
    default: break;
    }
    return std::min(radius, limit);
}

SkRRect whole_rows_rrect(corpus::Sequence& sequence, const SkRect& bounds) {
    const float limit = std::min(bounds.width(), bounds.height()) * 0.5F;
    std::array<SkVector, 4> radii{};
    for (SkVector& corner : radii) {
        const float across = whole_rows_radius(sequence, limit);
        const float down = sequence.pick(4U) == 0U ? whole_rows_radius(sequence, limit) : across;
        corner = SkVector::Make(across, down);
    }
    SkRRect rrect;
    rrect.setRectRadii(bounds, radii.data());
    return rrect;
}

// The outline scan converted whole, for comparison.
kernels::GeneratorStatus whole_conversion(const SkPath& path, const kernels::Edges edges, const SkIRect& area,
                                          kernels::CoverageScratch& scratch) {
    scratch.reserve(area_size(area), static_cast<std::size_t>(path.countPoints()));
    const kernels::MappedPath device = kernels::device_path(kernels::identity_map(), path, scratch);
    if (device.status != kernels::GeneratorStatus::written) return device.status;
    const kernels::GeneratorStatus status = kernels::path_coverage(device.path, edges, area, scratch);
    return status;
}

bool same_bytes(const char* name, const std::size_t index, const kernels::GeneratorStatus status,
                const kernels::CoverageView& view, const kernels::GeneratorStatus expected_status,
                const kernels::CoverageView& expected, const SkIRect& area) {
    if (status == kernels::GeneratorStatus::written && !whole_runs_hold(name, index, view)) return false;
    if (status != expected_status) {
        std::printf("%s case %zu: status %d, whole conversion %d\n", name, index, static_cast<int>(status),
                    static_cast<int>(expected_status));
        return false;
    }
    if (status != kernels::GeneratorStatus::written) return true;
    for (std::int32_t y = area.fTop; y < area.fBottom; ++y) {
        for (std::int32_t x = area.fLeft; x < area.fRight; ++x) {
            const std::uint32_t found = view_coverage(view, x, y);
            const std::uint32_t wanted = view_coverage(expected, x, y);
            if (found != wanted) {
                std::printf("%s case %zu: pixel (%d, %d) area (%d, %d, %d, %d): rows %u, whole conversion %u\n", name,
                            index, x, y, area.fLeft, area.fTop, area.fRight, area.fBottom, found, wanted);
                return false;
            }
        }
    }
    return true;
}

// rrect_whole_rows' promise against the whole conversion `whole` over
// `area`: its rows hold 255 across [left, right) and 0 beside, and the rows
// above and below, made over an area cut to them, are the same bytes.
bool whole_rows_hold(const std::size_t index, const SkRRect& shape, const SkIRect& area,
                     const kernels::CoverageScratch& whole) {
    const std::optional<blit::PixelRect> rows = kernels::rrect_whole_rows(kernels::identity_map(), shape);
    if (!rows.has_value()) return true;
    const kernels::CoverageView full = whole.view();
    for (std::int64_t y = std::max<std::int64_t>((*rows).top, area.fTop); y < std::min<std::int64_t>((*rows).bottom, area.fBottom); ++y) {
        for (std::int32_t x = area.fLeft; x < area.fRight; ++x) {
            const bool inside = x >= (*rows).left && x < (*rows).right;
            const std::uint32_t found = full.width == 0 ? 0U : view_coverage(full, x, static_cast<std::int32_t>(y));
            if (found != (inside ? 255U : 0U)) {
                std::printf("rrect_whole_rows case %zu: (%d, %lld) holds %u\n", index, x, static_cast<long long>(y), found);
                return false;
            }
        }
    }
    const std::array<SkIRect, 2> bands{
        SkIRect::MakeLTRB(area.fLeft, area.fTop, area.fRight,
                          std::min(area.fBottom, static_cast<std::int32_t>((*rows).top))),
        SkIRect::MakeLTRB(area.fLeft, std::max(area.fTop, static_cast<std::int32_t>((*rows).bottom)), area.fRight,
                          area.fBottom)};
    kernels::CoverageScratch band_scratch;
    for (const SkIRect& band : bands) {
        if (band.isEmpty()) continue;
        band_scratch.reserve(static_cast<std::size_t>(band.width()) * static_cast<std::size_t>(band.height()), 0U);
        const kernels::GeneratorStatus status =
            kernels::rrect_coverage(kernels::identity_map(), shape, kernels::Edges::antialiased, band, band_scratch);
        const kernels::CoverageView part = band_scratch.view();
        for (std::int32_t y = band.fTop; y < band.fBottom; ++y) {
            for (std::int32_t x = band.fLeft; x < band.fRight; ++x) {
                const std::uint32_t expected = full.width == 0 ? 0U : view_coverage(full, x, y);
                const std::uint32_t found = status == kernels::GeneratorStatus::written ? view_coverage(part, x, y) : 0U;
                if (expected != found) {
                    std::printf("rrect_whole_rows case %zu: band (%d, %d) %u, whole %u\n", index, x, y, found, expected);
                    return false;
                }
            }
        }
    }
    return true;
}

bool check_whole_rows(corpus::Sequence& sequence) {
    kernels::CoverageScratch scratch;
    kernels::CoverageScratch whole;
    for (std::size_t index = 0U; index < cases_per_generator * 4U; ++index) {
        const float left = static_cast<float>(sequence.pick(static_cast<std::size_t>(surface_width / 2)));
        const float top = static_cast<float>(sequence.pick(static_cast<std::size_t>(surface_height / 2)));
        const float width = static_cast<float>(1U + sequence.pick(static_cast<std::size_t>(surface_width / 2)));
        const float height = static_cast<float>(1U + sequence.pick(static_cast<std::size_t>(surface_height / 2)));
        const SkRect bounds = SkRect::MakeXYWH(left, top, width, height);
        // The area around the shape, or one cutting into it.
        SkIRect area = bounds.roundOut().makeOutset(1, 1);
        if (sequence.pick(3U) == 0U) area = random_area(sequence);
        const SkRRect outer = whole_rows_rrect(sequence, bounds);
        const bool ring = sequence.pick(2U) == 0U;
        // SkPathBuilder outlines an oval as an oval, not as the rounded
        // rectangle the generators convert: another outline, not compared.
        if (outer.isOval()) continue;
        scratch.reserve(area_size(area), 0U);
        if (!ring) {
            // Hard edges take the runs on a rectangle only; both are checked.
            const kernels::Edges edges = sequence.pick(3U) == 0U ? kernels::Edges::hard : kernels::Edges::antialiased;
            const kernels::GeneratorStatus status =
                kernels::rrect_coverage(kernels::identity_map(), outer, edges, area, scratch);
            SkPathBuilder builder;
            builder.addRRect(outer);
            const SkPath path = builder.detach();
            const kernels::GeneratorStatus expected = whole_conversion(path, edges, area, whole);
            if (!same_bytes("rrect_coverage rows", index, status, scratch.view(), expected, whole.view(), area)) {
                return false;
            }
            if (edges == kernels::Edges::antialiased && !whole_rows_hold(index, outer, area, whole)) return false;
            RRectJob job{};
            job.map = kernels::identity_map();
            job.rrect = outer;
            job.edges = edges;
            job.area = area;
            Single<RRectJob> single;
            run_single(job, single);
            if (!stream_is_the_plane("rrect_coverage rows stream", index, sequence, job, single)) return false;
            continue;
        }
        const float inset = static_cast<float>(1U + sequence.pick(5U));
        const SkRect inner_bounds = bounds.makeInset(inset, inset);
        if (inner_bounds.isEmpty()) continue;
        const SkRRect inner = whole_rows_rrect(sequence, inner_bounds);
        if (inner.isOval()) continue;
        const kernels::GeneratorStatus status =
            kernels::drrect_coverage(kernels::identity_map(), outer, inner, area, scratch);
        SkPathBuilder builder(SkPathFillType::kEvenOdd);
        builder.addRRect(outer, SkPathDirection::kCW);
        builder.addRRect(inner, SkPathDirection::kCCW);
        const SkPath path = builder.detach();
        const kernels::GeneratorStatus expected = whole_conversion(path, kernels::Edges::antialiased, area, whole);
        if (!same_bytes("drrect_coverage rows", index, status, scratch.view(), expected, whole.view(), area)) {
            return false;
        }
        DRRectJob job{};
        job.map = kernels::identity_map();
        job.outer = outer;
        job.inner = inner;
        job.area = area;
        Single<DRRectJob> single;
        run_single(job, single);
        if (!stream_is_the_plane("drrect_coverage rows stream", index, sequence, job, single)) return false;
    }
    return true;
}

// The rounded stroke against the canvas's ring of the outset and inset
// rounded rectangles the generator documents.
bool check_stroke_rrect(corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        StrokeRRectJob job{};
        job.map = random_map(sequence, false);
        job.area = random_area(sequence);
        job.rrect = random_rrect(sequence, local_rect(sequence, job.map));
        job.width = uniform(sequence, 0.25F, 8.0F) / smaller_scale(job.map);
        const float half = job.width * 0.5F;
        SkRRect outer;
        job.rrect.outset(half, half, &outer);
        SkRRect inner;
        job.rrect.inset(half, half, &inner);
        Canvas made = make_canvas(job.map, job.area);
        draw_drrect(canvas_of(made), outer, inner);
        Single<StrokeRRectJob> single;
        run_single(job, single);
        if (!same_coverage("stroke_rrect_coverage", index, single.status, single.scratch.view(), job.area, made,
                           1U)) {
            return false;
        }
        if (!threads_agree("stroke_rrect_coverage", index, job, single)) return false;
        if (!stream_is_the_plane("stroke_rrect_coverage stream", index, sequence, job, single)) return false;
    }
    return true;
}

// Against the canvas's own line (within 1): the hairline against its
// hairline, a line with a width against its stroked drawLine, whose
// outline Skia's stroker makes (the generator takes its outline the same
// way).
bool check_line(corpus::Sequence& sequence) {
    constexpr std::array<SkPaint::Cap, 3> caps{SkPaint::kButt_Cap, SkPaint::kRound_Cap, SkPaint::kSquare_Cap};
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        LineJob job{};
        job.map = random_map(sequence, false);
        job.area = random_area(sequence);
        const SkRect span = local_rect(sequence, job.map);
        const bool flipped = sequence.pick(2U) == 0U;
        job.from = SkPoint::Make(span.left(), flipped ? span.bottom() : span.top());
        job.to = SkPoint::Make(span.right(), flipped ? span.top() : span.bottom());
        if (sequence.pick(8U) == 0U) job.to = SkPoint::Make(span.right(), job.from.fY);
        job.cap = caps[sequence.pick(caps.size())];
        const bool hairline = sequence.pick(4U) == 0U;
        job.width = hairline ? 0.0F : uniform(sequence, 1.25F, 7.0F) / smaller_scale(job.map);
        Canvas made = make_canvas(job.map, job.area);
        SkPaint paint = white_paint(true);
        paint.setStyle(SkPaint::kStroke_Style);
        paint.setStrokeWidth(job.width);
        paint.setStrokeCap(job.cap);
        canvas_of(made).drawLine(job.from, job.to, paint);
        Single<LineJob> single;
        run_single(job, single);
        if (!same_coverage("line_coverage", index, single.status, single.scratch.view(), job.area, made, 1U)) {
            return false;
        }
        if (!threads_agree("line_coverage", index, job, single)) return false;
        if (!hairline && !stream_is_the_plane("line_coverage stream", index, sequence, job, single)) return false;
    }
    return true;
}

SkPath random_path(corpus::Sequence& sequence, const SkRect& outer, const float inset) {
    const SkRect inner = outer.makeInset(inset, inset);
    const std::uint32_t shape = static_cast<std::uint32_t>(sequence.pick(4U));
    SkPathBuilder builder(shape >= 2U ? SkPathFillType::kWinding : SkPathFillType::kEvenOdd);
    if (shape == 0U) {
        builder.addRect(outer);
        if (!inner.isEmpty()) builder.addRect(inner);
    } else if (shape == 1U) {
        builder.addRect(outer);
        builder.addOval(inner.isEmpty() ? outer : inner);
    } else if (shape == 2U) {
        builder.moveTo(outer.left(), outer.bottom());
        builder.quadTo(outer.centerX(), outer.top() - outer.height() * 0.3F, outer.right(), outer.bottom());
        builder.close();
    } else {
        // A crossing star of cubics: winding fills where it overlaps itself.
        builder.moveTo(outer.left(), outer.centerY());
        builder.cubicTo(outer.centerX(), outer.top(), outer.centerX(), outer.bottom(), outer.right(),
                        outer.centerY());
        builder.lineTo(outer.centerX(), outer.bottom());
        builder.lineTo(outer.centerX(), outer.top());
        builder.close();
    }
    return builder.detach();
}

bool check_path(corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        PathJob job{};
        job.map = random_map(sequence, true);
        job.area = random_area(sequence);
        const SkRect outer = local_rect(sequence, job.map);
        const SkPath path = random_path(sequence, outer, uniform(sequence, 0.0F, 3.0F) / smaller_scale(job.map));
        job.path = &path;
        job.edges = sequence.pick(4U) == 0U ? kernels::Edges::hard : kernels::Edges::antialiased;
        Canvas made = make_canvas(job.map, job.area);
        canvas_of(made).drawPath(path, white_paint(job.edges == kernels::Edges::antialiased));
        Single<PathJob> single;
        run_single(job, single);
        if (!same_coverage("path_coverage", index, single.status, single.scratch.view(), job.area, made, 1U)) {
            return false;
        }
        if (!threads_agree("path_coverage", index, job, single)) return false;
        if (!stream_is_the_plane("path_coverage stream", index, sequence, job, single)) return false;
    }
    return true;
}

// The prepared outline against SkCanvas::drawPath with the stroke's paint.
// Widths stay at a device pixel or more, where the canvas strokes rather than
// drawing a modulated hairline.
bool check_stroke(corpus::Sequence& sequence) {
    constexpr std::array<SkPaint::Cap, 3> caps{SkPaint::kButt_Cap, SkPaint::kRound_Cap, SkPaint::kSquare_Cap};
    constexpr std::array<SkPaint::Join, 3> joins{SkPaint::kMiter_Join, SkPaint::kRound_Join, SkPaint::kBevel_Join};
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        StrokeJob job{};
        job.map = random_map(sequence, false);
        job.area = random_area(sequence);
        const SkRect outer = local_rect(sequence, job.map);
        const SkPath path = random_path(sequence, outer, uniform(sequence, 0.0F, 3.0F) / smaller_scale(job.map));
        const float width = uniform(sequence, 1.25F, 6.0F) / smaller_scale(job.map);
        const std::array<float, 2> dashes{uniform(sequence, 1.0F, 6.0F), uniform(sequence, 1.0F, 6.0F)};
        const bool dashed = sequence.pick(3U) == 0U;
        const SkSpan<const float> intervals =
            dashed ? SkSpan<const float>(dashes.data(), dashes.size()) : SkSpan<const float>();
        const SkPaint::Join join = joins[sequence.pick(joins.size())];
        const SkPaint::Cap cap = caps[sequence.pick(caps.size())];
        const float phase = uniform(sequence, 0.0F, 4.0F);
        kernels::PreparedStroke stroke;
        if (!stroke.prepare(SK_ColorWHITE, width, join, cap, 4.0F, intervals, phase)) {
            std::printf("stroke_coverage case %zu: the stroke was refused\n", index);
            return false;
        }
        const float resolution = std::max(std::abs(job.map.scale_x), std::abs(job.map.scale_y));
        kernels::PreparedStrokeOutline outline;
        if (!outline.prepare(path, stroke, resolution)) {
            std::printf("stroke_coverage case %zu: no outline\n", index);
            return false;
        }
        job.stroke = &outline;
        Canvas made = make_canvas(job.map, job.area);
        canvas_of(made).drawPath(path, stroke.paint());
        Single<StrokeJob> single;
        run_single(job, single);
        if (!same_coverage("stroke_coverage", index, single.status, single.scratch.view(), job.area, made, 1U)) {
            return false;
        }
        if (!threads_agree("stroke_coverage", index, job, single)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Ramps.

std::uint32_t word_at(const kernels::PixelView& view, const std::int32_t x, const std::int32_t y) {
    std::uint32_t word = 0U;
    const std::size_t at = static_cast<std::size_t>(y - view.top) * view.row_bytes +
                           static_cast<std::size_t>(x - view.left) * 4U;
    std::memcpy(&word, view.pixels.data() + at, sizeof(word));
    return word;
}

bool words_within(const std::uint32_t a, const std::uint32_t b, const std::uint32_t tolerance) {
    for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
        if (difference((a >> shift) & 0xFFU, (b >> shift) & 0xFFU) > tolerance) return false;
    }
    return true;
}

// A pixel's position t, derived per pixel; nothing where the focal gradient
// has none or the pixel sits on a boundary where the generator's own
// arithmetic may fall either way (skipped).
struct Position final {
    double t{};
    bool defined{};
    bool borderline{};
};

Position reference_position(const kernels::DeviceMap& map, const kernels::GradientGeometry& geometry,
                            const std::int32_t x, const std::int32_t y) {
    Position position{};
    position.defined = true;
    const double local_x =
        (static_cast<double>(x) + 0.5 - static_cast<double>(map.translate_x)) / static_cast<double>(map.scale_x);
    const double local_y =
        (static_cast<double>(y) + 0.5 - static_cast<double>(map.translate_y)) / static_cast<double>(map.scale_y);
    if (const kernels::LinearGradient* linear = std::get_if<kernels::LinearGradient>(&geometry)) {
        const double dx = static_cast<double>((*linear).to.fX) - static_cast<double>((*linear).from.fX);
        const double dy = static_cast<double>((*linear).to.fY) - static_cast<double>((*linear).from.fY);
        const double along = (local_x - static_cast<double>((*linear).from.fX)) * dx +
                             (local_y - static_cast<double>((*linear).from.fY)) * dy;
        position.t = along / (dx * dx + dy * dy);
    } else if (const kernels::RadialGradient* radial = std::get_if<kernels::RadialGradient>(&geometry)) {
        const double dx = local_x - static_cast<double>((*radial).centre.fX);
        const double dy = local_y - static_cast<double>((*radial).centre.fY);
        position.t = std::sqrt(dx * dx + dy * dy) / static_cast<double>((*radial).radius);
    } else if (const kernels::ConicGradient* conic = std::get_if<kernels::ConicGradient>(&geometry)) {
        const double dx = local_x - static_cast<double>((*conic).centre.fX);
        const double dy = local_y - static_cast<double>((*conic).centre.fY);
        double degrees = stxlib::math::atan2(dy, dx) * 180.0 / 3.14159265358979323846;
        if (degrees < 0.0) degrees += 360.0;
        const double start = static_cast<double>((*conic).start_degrees);
        position.t = (degrees - start) / (static_cast<double>((*conic).end_degrees) - start);
        // The seam along +x, where the angle wraps.
        position.borderline = std::abs(dy) < 1e-6 && dx > 0.0;
    } else if (const kernels::FocalGradient* focal = std::get_if<kernels::FocalGradient>(&geometry)) {
        const double dx = static_cast<double>((*focal).centre.fX) - static_cast<double>((*focal).focal.fX);
        const double dy = static_cast<double>((*focal).centre.fY) - static_cast<double>((*focal).focal.fY);
        // The circle of r0 + t (r - r0) about focal + t d (SVG 2's fr as r0):
        // the larger t whose radius is not negative, else the smaller.
        const double start_radius = static_cast<double>((*focal).focal_radius);
        const double growth = static_cast<double>((*focal).radius) - start_radius;
        const double qx = local_x - static_cast<double>((*focal).focal.fX);
        const double qy = local_y - static_cast<double>((*focal).focal.fY);
        const double a = dx * dx + dy * dy - growth * growth;
        const double b = qx * dx + qy * dy + start_radius * growth;
        const double c = qx * qx + qy * qy - start_radius * start_radius;
        position.defined = false;
        if (std::abs(a) < 1e-9) {
            position.borderline = true;
        } else {
            const double discriminant = b * b - a * c;
            position.borderline = std::abs(discriminant) <= 1e-7 * (b * b + std::abs(a * c));
            if (discriminant >= 0.0) {
                const double root = std::sqrt(discriminant);
                const double larger = std::max((b + root) / a, (b - root) / a);
                const double smaller = std::min((b + root) / a, (b - root) / a);
                const double chosen = start_radius + larger * growth >= 0.0 ? larger : smaller;
                const double chosen_radius = start_radius + chosen * growth;
                position.defined = chosen_radius >= 0.0;
                position.borderline = position.borderline || std::abs(chosen_radius) < 1e-9 ||
                                      std::abs(start_radius + larger * growth) < 1e-9;
                position.t = chosen;
            }
        }
    }
    return position;
}

// The entry a position picks under a spread; -1 for transparent.
std::int32_t reference_entry(const Position& position, const kernels::GradientSpread spread, bool& borderline) {
    borderline = position.borderline;
    if (!position.defined) return -1;
    const double t = position.t;
    const double nearest = std::round(t);
    if (spread != kernels::GradientSpread::pad && std::abs(t - nearest) < 1e-7) borderline = true;
    double folded = t;
    switch (spread) {
    case kernels::GradientSpread::pad:
        folded = std::clamp(t, 0.0, 1.0);
        break;
    case kernels::GradientSpread::repeat:
        folded = t - std::floor(t);
        break;
    case kernels::GradientSpread::reflect:
        folded = std::abs(t - 2.0 * std::floor(t / 2.0) - 1.0);
        folded = 1.0 - folded;
        break;
    case kernels::GradientSpread::decal:
        if (t < 0.0 || t > 1.0) return -1;
        break;
    }
    const double scaled = folded * static_cast<double>(kernels::ramp_entries - 1U);
    if (std::abs(scaled - std::floor(scaled) - 0.5) < 1e-5) borderline = true;
    const std::int32_t entry = static_cast<std::int32_t>(std::lround(scaled));
    return entry;
}

kernels::GradientGeometry random_geometry(corpus::Sequence& sequence, const kernels::DeviceMap& map,
                                          const bool well_behaved_focal) {
    const SkRect span = local_rect(sequence, map);
    const SkPoint centre = SkPoint::Make(span.centerX(), span.centerY());
    const float radius = std::max(0.5F / smaller_scale(map), std::max(span.width(), span.height()) * 0.5F);
    switch (sequence.pick(4U)) {
    case 0U: {
        kernels::LinearGradient linear{};
        linear.from = SkPoint::Make(span.left(), span.top());
        linear.to = SkPoint::Make(span.right() + 1.0F, span.bottom());
        return linear;
    }
    case 1U: {
        kernels::RadialGradient radial{};
        radial.centre = centre;
        radial.radius = radius;
        return radial;
    }
    case 2U: {
        kernels::ConicGradient conic{};
        conic.centre = centre;
        conic.start_degrees = uniform(sequence, 0.0F, 90.0F);
        conic.end_degrees = uniform(sequence, 180.0F, 360.0F);
        return conic;
    }
    default: {
        kernels::FocalGradient focal{};
        focal.centre = centre;
        focal.radius = radius;
        const float reach = well_behaved_focal ? 0.8F : 1.6F;
        const float focal_x = uniform(sequence, -reach, reach);
        const float focal_y = uniform(sequence, -reach, reach);
        focal.focal = SkPoint::Make(centre.fX + radius * focal_x * 0.7F, centre.fY + radius * focal_y * 0.7F);
        // Half the focal gradients start from a circle (SVG 2's fr).
        if (sequence.pick(2U) == 0U) focal.focal_radius = radius * uniform(sequence, 0.0F, 0.4F);
        return focal;
    }
    }
}

struct RampStops final {
    std::array<SkColor, 4> colours{};
    std::array<float, 4> offsets{};
    std::size_t count{};
    bool spaced{};
};

// Evenly spaced stops when `spaced`: the canvas comparison needs segments
// wide enough that a ramp entry's step stays within its tolerance.
RampStops random_stops(corpus::Sequence& sequence, const bool spaced) {
    RampStops stops{};
    stops.count = 2U + sequence.pick(3U);
    stops.spaced = spaced || sequence.pick(3U) == 0U;
    for (std::size_t index = 0U; index < stops.count; ++index) stops.colours[index] = random_color(sequence);
    for (std::size_t index = 0U; index < stops.count; ++index) stops.offsets[index] = uniform(sequence, 0.0F, 1.0F);
    std::sort(stops.offsets.begin(), stops.offsets.begin() + static_cast<std::ptrdiff_t>(stops.count));
    if (stops.spaced) {
        for (std::size_t index = 0U; index < stops.count; ++index) {
            stops.offsets[index] = static_cast<float>(index) / static_cast<float>(stops.count - 1U);
        }
    }
    return stops;
}

// Skia's gradient for the same stops and geometry (clamped), or null.
sk_sp<SkShader> skia_gradient(const RampStops& stops, const kernels::GradientGeometry& geometry) {
    std::array<SkColor4f, 4> colours{};
    for (std::size_t index = 0U; index < stops.count; ++index) colours[index] = SkColor4f::FromColor(stops.colours[index]);
    const SkGradient::Colors described(SkSpan<const SkColor4f>(colours.data(), stops.count),
                                       SkSpan<const float>(stops.offsets.data(), stops.count), SkTileMode::kClamp,
                                       SkColorSpace::MakeSRGB());
    const SkGradient gradient(described, SkGradient::Interpolation());
    SkGradientShaderResult made{};
    if (const kernels::LinearGradient* linear = std::get_if<kernels::LinearGradient>(&geometry)) {
        const SkPoint points[2]{(*linear).from, (*linear).to};
        made = SkShaders::LinearGradient(points, gradient);
    } else if (const kernels::RadialGradient* radial = std::get_if<kernels::RadialGradient>(&geometry)) {
        made = SkShaders::RadialGradient((*radial).centre, (*radial).radius, gradient);
    } else if (const kernels::ConicGradient* conic = std::get_if<kernels::ConicGradient>(&geometry)) {
        made = SkShaders::SweepGradient((*conic).centre, (*conic).start_degrees, (*conic).end_degrees, gradient);
    } else if (const kernels::FocalGradient* focal = std::get_if<kernels::FocalGradient>(&geometry)) {
        made = SkShaders::TwoPointConicalGradient((*focal).focal, (*focal).focal_radius, (*focal).centre, (*focal).radius,
                                                  gradient);
    }
    if (made.rejection != SkGradientRejection::kNone) return nullptr;
    return made.shader;
}

bool check_ramp_table() {
    const std::array<SkColor, 2> colours{SkColorSetARGB(128, 255, 0, 0), SkColorSetARGB(255, 0, 0, 255)};
    kernels::PreparedRamp ramp;
    if (!ramp.prepare(SkSpan<const SkColor>(colours.data(), colours.size()), SkSpan<const float>(),
                      kernels::GradientSpread::pad)) {
        std::puts("PreparedRamp: two evenly spaced colours were refused");
        return false;
    }
    const std::uint32_t first = ramp.table()[0];
    const std::uint32_t last = ramp.table()[kernels::ramp_entries - 1U];
    // Premultiplied BGRA words: red 255 at alpha 128 is 128.
    if (first != 0x80800000U || last != 0xFF0000FFU) {
        std::printf("PreparedRamp: ends %08x %08x\n", first, last);
        return false;
    }
    const std::array<float, 2> decreasing{0.7F, 0.2F};
    if (ramp.prepare(SkSpan<const SkColor>(colours.data(), colours.size()),
                     SkSpan<const float>(decreasing.data(), decreasing.size()), kernels::GradientSpread::pad) ||
        ramp.prepared()) {
        std::puts("PreparedRamp: decreasing offsets were accepted");
        return false;
    }
    return true;
}

bool check_gradient(corpus::Sequence& sequence) {
    constexpr std::array<kernels::GradientSpread, 4> spreads{kernels::GradientSpread::pad,
                                                             kernels::GradientSpread::repeat,
                                                             kernels::GradientSpread::reflect,
                                                             kernels::GradientSpread::decal};
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        const kernels::GradientSpread spread = spreads[sequence.pick(spreads.size())];
        const RampStops stops = random_stops(sequence, spread == kernels::GradientSpread::pad);
        kernels::PreparedRamp ramp;
        const SkSpan<const float> offsets =
            stops.spaced ? SkSpan<const float>() : SkSpan<const float>(stops.offsets.data(), stops.count);
        if (!ramp.prepare(SkSpan<const SkColor>(stops.colours.data(), stops.count), offsets, spread)) {
            std::printf("gradient_pixels case %zu: the ramp was refused\n", index);
            return false;
        }
        GradientJob job{};
        job.map = random_map(sequence, true);
        job.area = random_area(sequence);
        const bool against_skia = spread == kernels::GradientSpread::pad;
        job.geometry = random_geometry(sequence, job.map, against_skia);
        job.ramp = &ramp;
        Single<GradientJob> single;
        run_single(job, single);
        if (single.status != kernels::GeneratorStatus::written) {
            std::printf("gradient_pixels case %zu: status %d\n", index, static_cast<int>(single.status));
            return false;
        }
        const kernels::PixelView view = single.scratch.view();
        for (std::int32_t y = job.area.fTop; y < job.area.fBottom; ++y) {
            for (std::int32_t x = job.area.fLeft; x < job.area.fRight; ++x) {
                bool borderline = false;
                const std::int32_t entry =
                    reference_entry(reference_position(job.map, job.geometry, x, y), spread, borderline);
                if (borderline) continue;
                const std::uint32_t expected = entry < 0 ? 0U : ramp.table()[static_cast<std::size_t>(entry)];
                const std::uint32_t found = word_at(view, x, y);
                if (expected != found) {
                    std::printf("gradient_pixels case %zu: pixel (%d, %d) kind %zu spread %d: expected %08x, found "
                                "%08x\n",
                                index, x, y, job.geometry.index(), static_cast<int>(spread), expected, found);
                    return false;
                }
            }
        }
        if (against_skia) {
            const sk_sp<SkShader> shader = skia_gradient(stops, job.geometry);
            if (shader != nullptr) {
                Canvas made = make_canvas(job.map, job.area);
                SkPaint paint;
                paint.setShader(shader);
                canvas_of(made).drawPaint(paint);
                for (std::int32_t y = job.area.fTop; y < job.area.fBottom; ++y) {
                    for (std::int32_t x = job.area.fLeft; x < job.area.fRight; ++x) {
                        const Position position = reference_position(job.map, job.geometry, x, y);
                        const bool seam = std::holds_alternative<kernels::ConicGradient>(job.geometry) &&
                                          (position.t < 0.01 || position.t > 0.99);
                        if (seam || position.borderline || !position.defined) continue;
                        std::uint32_t expected = 0U;
                        std::memcpy(&expected,
                                    made.pixels.data() + static_cast<std::size_t>(y) * surface_row_bytes +
                                        static_cast<std::size_t>(x) * 4U,
                                    sizeof(expected));
                        const std::uint32_t found = word_at(view, x, y);
                        if (!words_within(expected, found, 3U)) {
                            std::printf("gradient_pixels case %zu (Skia): pixel (%d, %d) kind %zu: canvas %08x, "
                                        "generator %08x\n",
                                        index, x, y, job.geometry.index(), expected, found);
                            return false;
                        }
                    }
                }
            }
        }
        if (!threads_agree("gradient_pixels", index, job, single)) return false;
    }
    return true;
}

// shader_pixels against the canvas filling the area with the shader's paint
// on transparent pixels (within 1).
bool check_shader(corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        const RampStops stops = random_stops(sequence, false);
        ShaderJob job{};
        job.map = random_map(sequence, false);
        job.area = random_area(sequence);
        const kernels::GradientGeometry geometry = random_geometry(sequence, job.map, true);
        kernels::PreparedShader shader;
        shader.prepare(skia_gradient(stops, geometry));
        if (!shader.prepared()) continue;
        job.shader = &shader;
        Canvas made = make_canvas(job.map, job.area);
        canvas_of(made).drawPaint(shader.paint(kernels::Edges::hard));
        Single<ShaderJob> single;
        run_single(job, single);
        if (single.status != kernels::GeneratorStatus::written) {
            std::printf("shader_pixels case %zu: status %d\n", index, static_cast<int>(single.status));
            return false;
        }
        const kernels::PixelView view = single.scratch.view();
        for (std::int32_t y = job.area.fTop; y < job.area.fBottom; ++y) {
            for (std::int32_t x = job.area.fLeft; x < job.area.fRight; ++x) {
                std::uint32_t expected = 0U;
                std::memcpy(&expected,
                            made.pixels.data() + static_cast<std::size_t>(y) * surface_row_bytes +
                                static_cast<std::size_t>(x) * 4U,
                            sizeof(expected));
                const std::uint32_t found = word_at(view, x, y);
                if (!words_within(expected, found, 1U)) {
                    std::printf("shader_pixels case %zu: pixel (%d, %d): canvas %08x, generator %08x\n", index, x, y,
                                expected, found);
                    return false;
                }
            }
        }
        if (!threads_agree("shader_pixels", index, job, single)) return false;
    }
    return true;
}

// apply_coverage: each channel round(p * c / 255), transparent outside the
// coverage; checked against the unmasked gradient and the coverage.
bool check_apply_coverage(corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        const RampStops stops = random_stops(sequence, false);
        kernels::PreparedRamp ramp;
        if (!ramp.prepare(SkSpan<const SkColor>(stops.colours.data(), stops.count),
                          SkSpan<const float>(stops.offsets.data(), stops.count), kernels::GradientSpread::reflect)) {
            std::printf("apply_coverage case %zu: the ramp was refused\n", index);
            return false;
        }
        MaskedGradientJob job{};
        job.gradient.map = random_map(sequence, false);
        job.gradient.area = random_area(sequence);
        job.gradient.geometry = random_geometry(sequence, job.gradient.map, true);
        job.gradient.ramp = &ramp;
        // The coverage: a rounded rectangle over an area that overlaps the
        // gradient's only in part.
        kernels::CoverageScratch coverage;
        const SkIRect coverage_area = random_area(sequence);
        coverage.reserve(area_size(coverage_area), 0U);
        const SkRRect rrect = random_rrect(sequence, local_rect(sequence, job.gradient.map));
        const kernels::GeneratorStatus shaped =
            kernels::rrect_coverage(job.gradient.map, rrect, kernels::Edges::antialiased, coverage_area, coverage);
        if (shaped != kernels::GeneratorStatus::written && shaped != kernels::GeneratorStatus::nothing) {
            std::printf("apply_coverage case %zu: the coverage was refused\n", index);
            return false;
        }
        job.coverage = coverage.view();
        Single<GradientJob> plain;
        run_single(job.gradient, plain);
        Single<MaskedGradientJob> single;
        run_single(job, single);
        if (plain.status != kernels::GeneratorStatus::written || single.status != kernels::GeneratorStatus::written) {
            std::printf("apply_coverage case %zu: status %d\n", index, static_cast<int>(single.status));
            return false;
        }
        const kernels::PixelView unmasked = plain.scratch.view();
        const kernels::PixelView masked = single.scratch.view();
        const SkIRect area = job.gradient.area;
        for (std::int32_t y = area.fTop; y < area.fBottom; ++y) {
            for (std::int32_t x = area.fLeft; x < area.fRight; ++x) {
                const std::uint32_t c = view_coverage(job.coverage, x, y);
                const std::uint32_t p = word_at(unmasked, x, y);
                std::uint32_t expected = 0U;
                for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
                    const std::uint32_t channel = (p >> shift) & 0xFFU;
                    const std::uint32_t product = static_cast<std::uint32_t>(
                        std::lround(static_cast<double>(channel * c) / 255.0));
                    expected |= product << shift;
                }
                const std::uint32_t found = word_at(masked, x, y);
                if (expected != found) {
                    std::printf("apply_coverage case %zu: pixel (%d, %d): expected %08x, found %08x\n", index, x, y,
                                expected, found);
                    return false;
                }
            }
        }
        if (!threads_agree("apply_coverage", index, job, single)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Blur.

// One box over a line, summed directly: out[i] = round(mean of in[i + low ..
// i + high]), zero beyond the ends.
std::vector<std::uint32_t> reference_box(const std::vector<std::uint32_t>& line, const std::int32_t low,
                                         const std::int32_t high) {
    const std::int32_t length = static_cast<std::int32_t>(line.size());
    const std::uint32_t size = static_cast<std::uint32_t>(high - low + 1);
    std::vector<std::uint32_t> out(line.size(), 0U);
    for (std::int32_t index = 0; index < length; ++index) {
        std::uint32_t total = 0U;
        for (std::int32_t at = index + low; at <= index + high; ++at) {
            if (at >= 0 && at < length) total += line[static_cast<std::size_t>(at)];
        }
        out[static_cast<std::size_t>(index)] = (total + size / 2U) / size;
    }
    return out;
}

std::vector<std::uint32_t> reference_three_boxes(const std::vector<std::uint32_t>& line, const std::int32_t size) {
    if (size < 1) return line;
    if ((size & 1) != 0) {
        const std::int32_t reach = (size - 1) / 2;
        return reference_box(reference_box(reference_box(line, -reach, reach), -reach, reach), -reach, reach);
    }
    const std::int32_t half = size / 2;
    return reference_box(reference_box(reference_box(line, -half, half - 1), -half + 1, half), -half, half);
}

bool check_blur(corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        const std::int32_t width = 1 + static_cast<std::int32_t>(sequence.pick(24U));
        const std::int32_t height = 1 + static_cast<std::int32_t>(sequence.pick(24U));
        const std::size_t row_bytes = static_cast<std::size_t>(width) + sequence.pick(5U);
        std::vector<std::uint8_t> source_bytes(row_bytes * static_cast<std::size_t>(height), std::uint8_t{0U});
        for (std::int32_t y = 0; y < height; ++y) {
            for (std::int32_t x = 0; x < width; ++x) {
                const std::size_t at = static_cast<std::size_t>(y) * row_bytes + static_cast<std::size_t>(x);
                source_bytes[at] = sequence.pick(3U) == 0U ? std::uint8_t{0U}
                                                           : static_cast<std::uint8_t>(sequence.pick(256U));
            }
        }
        BlurJob job{};
        job.source.pixels = std::span<const std::uint8_t>(source_bytes.data(), source_bytes.size());
        job.source.row_bytes = row_bytes;
        job.source.width = width;
        job.source.height = height;
        job.source.left = static_cast<std::int32_t>(sequence.pick(40U)) - 20;
        job.source.top = static_cast<std::int32_t>(sequence.pick(40U)) - 20;
        job.sigma = sequence.pick(8U) == 0U ? uniform(sequence, 0.0F, 0.3F) : uniform(sequence, 0.3F, 6.0F);
        Single<BlurJob> single;
        run_single(job, single);
        if (single.status != kernels::GeneratorStatus::written) {
            std::printf("blur_coverage case %zu: status %d\n", index, static_cast<int>(single.status));
            return false;
        }
        // The reference: the SVG box size, three boxes across each row in its
        // margin, then down each column.
        const std::int32_t margin = kernels::blur_margin(job.sigma).value_or(-1);
        const double factor = 3.0 * std::sqrt(2.0 * 3.14159265358979323846) / 4.0;
        const std::int32_t size = static_cast<std::int32_t>(std::floor(static_cast<double>(job.sigma) * factor + 0.5));
        const std::int32_t expected_margin = size < 1 ? 0 : (3 * size) / 2;
        if (margin != expected_margin) {
            std::printf("blur_margin case %zu: sigma %g gives %d, expected %d\n", index,
                        static_cast<double>(job.sigma), margin, expected_margin);
            return false;
        }
        const std::int32_t out_width = width + 2 * margin;
        const std::int32_t out_height = height + 2 * margin;
        std::vector<std::uint32_t> grid(static_cast<std::size_t>(out_width) * static_cast<std::size_t>(out_height), 0U);
        for (std::int32_t y = 0; y < height; ++y) {
            std::vector<std::uint32_t> line(static_cast<std::size_t>(out_width), 0U);
            for (std::int32_t x = 0; x < width; ++x) {
                line[static_cast<std::size_t>(x + margin)] =
                    source_bytes[static_cast<std::size_t>(y) * row_bytes + static_cast<std::size_t>(x)];
            }
            const std::vector<std::uint32_t> blurred = reference_three_boxes(line, size);
            for (std::int32_t x = 0; x < out_width; ++x) {
                grid[static_cast<std::size_t>(y + margin) * static_cast<std::size_t>(out_width) +
                     static_cast<std::size_t>(x)] = blurred[static_cast<std::size_t>(x)];
            }
        }
        for (std::int32_t x = 0; x < out_width; ++x) {
            std::vector<std::uint32_t> column(static_cast<std::size_t>(out_height), 0U);
            for (std::int32_t y = 0; y < out_height; ++y) {
                column[static_cast<std::size_t>(y)] =
                    grid[static_cast<std::size_t>(y) * static_cast<std::size_t>(out_width) + static_cast<std::size_t>(x)];
            }
            const std::vector<std::uint32_t> blurred = reference_three_boxes(column, size);
            for (std::int32_t y = 0; y < out_height; ++y) {
                grid[static_cast<std::size_t>(y) * static_cast<std::size_t>(out_width) + static_cast<std::size_t>(x)] =
                    blurred[static_cast<std::size_t>(y)];
            }
        }
        const kernels::CoverageView view = single.scratch.view();
        if (view.width != out_width || view.height != out_height || view.left != job.source.left - margin ||
            view.top != job.source.top - margin) {
            std::printf("blur_coverage case %zu: the result's place is wrong\n", index);
            return false;
        }
        for (std::int32_t y = 0; y < out_height; ++y) {
            for (std::int32_t x = 0; x < out_width; ++x) {
                const std::uint32_t expected =
                    grid[static_cast<std::size_t>(y) * static_cast<std::size_t>(out_width) + static_cast<std::size_t>(x)];
                const std::uint32_t found =
                    view.pixels[static_cast<std::size_t>(y) * view.row_bytes + static_cast<std::size_t>(x)];
                if (expected != found) {
                    std::printf("blur_coverage case %zu: sigma %g pixel (%d, %d): expected %u, found %u\n", index,
                                static_cast<double>(job.sigma), x, y, expected, found);
                    return false;
                }
            }
        }
        if (!threads_agree("blur_coverage", index, job, single)) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Glyphs.

bool check_glyph_origin() {
    struct Case final {
        double x;
        double y;
        std::int64_t pixel_x;
        std::int64_t pixel_y;
        std::int32_t phase_x;
    };
    constexpr std::array<Case, 5> cases{{
        {10.0, 20.4, 10, 20, 0},
        {10.5, 20.6, 10, 21, 32},
        {-0.25, -3.2, -1, -3, 48},
        {3.0 + 63.0 / 64.0, 0.0, 3, 0, 63},
        {-2.0, 7.5, -2, 8, 0},
    }};
    for (const Case& one : cases) {
        const kernels::GlyphOrigin origin = kernels::glyph_origin(one.x, one.y);
        if (origin.pixel_x != one.pixel_x || origin.pixel_y != one.pixel_y || origin.phase_x != one.phase_x) {
            std::printf("glyph_origin (%g, %g): (%lld, %lld) phase %d\n", one.x, one.y,
                        static_cast<long long>(origin.pixel_x), static_cast<long long>(origin.pixel_y),
                        origin.phase_x);
            return false;
        }
    }
    return true;
}

// The glyphs combined in order over the union of their masks, limited to the
// window: GUI.Forms' glyph-run combine, c + p * (255 - c) / 255.
bool check_glyph(corpus::Sequence& sequence) {
    constexpr std::size_t most_glyphs = 6U;
    for (std::size_t index = 0U; index < cases_per_generator; ++index) {
        const std::size_t count = 1U + sequence.pick(most_glyphs);
        std::array<std::vector<std::uint8_t>, most_glyphs> storage{};
        std::array<kernels::GlyphMask, most_glyphs> glyphs{};
        for (std::size_t glyph = 0U; glyph < count; ++glyph) {
            kernels::GlyphMask& mask = glyphs[glyph];
            mask.width = static_cast<std::int32_t>(sequence.pick(12U));
            mask.height = static_cast<std::int32_t>(sequence.pick(14U));
            mask.row_bytes = static_cast<std::size_t>(mask.width) + sequence.pick(4U);
            mask.left = static_cast<std::int32_t>(sequence.pick(48U)) - 8;
            mask.top = static_cast<std::int32_t>(sequence.pick(30U)) - 8;
            storage[glyph].assign(mask.row_bytes * static_cast<std::size_t>(mask.height), std::uint8_t{0U});
            for (std::uint8_t& byte : storage[glyph]) byte = static_cast<std::uint8_t>(sequence.pick(256U));
            mask.pixels = std::span<const std::uint8_t>(storage[glyph].data(), storage[glyph].size());
        }
        GlyphJob job{};
        job.glyphs = SkSpan<const kernels::GlyphMask>(glyphs.data(), count);
        if (sequence.pick(2U) == 0U) {
            const std::int32_t window_x = static_cast<std::int32_t>(sequence.pick(30U)) - 4;
            const std::int32_t window_y = static_cast<std::int32_t>(sequence.pick(20U)) - 4;
            const std::int32_t window_width = 1 + static_cast<std::int32_t>(sequence.pick(30U));
            const std::int32_t window_height = 1 + static_cast<std::int32_t>(sequence.pick(20U));
            job.window = SkIRect::MakeXYWH(window_x, window_y, window_width, window_height);
        }
        // The reference union, outside count and combine.
        SkIRect bounds = SkIRect::MakeEmpty();
        std::uint32_t expected_outside = 0U;
        for (std::size_t glyph = 0U; glyph < count; ++glyph) {
            const kernels::GlyphMask& mask = glyphs[glyph];
            if (mask.width == 0 || mask.height == 0) continue;
            const SkIRect placed = SkIRect::MakeXYWH(mask.left, mask.top, mask.width, mask.height);
            if (job.window.has_value() && !SkIRect::Intersects(placed, *job.window)) {
                expected_outside += 1U;
                continue;
            }
            bounds.join(placed);
        }
        if (job.window.has_value() && !bounds.intersect(*job.window)) bounds = SkIRect::MakeEmpty();
        kernels::CoverageScratch scratch;
        job.reserve(scratch);
        std::uint32_t outside = 0U;
        const kernels::GeneratorStatus status = kernels::glyph_coverage(job.glyphs, job.window, scratch, outside);
        const kernels::GeneratorStatus expected_status =
            bounds.isEmpty() ? kernels::GeneratorStatus::nothing : kernels::GeneratorStatus::written;
        if (status != expected_status || outside != expected_outside) {
            std::printf("glyph_coverage case %zu: status %d outside %u, expected %d and %u\n", index,
                        static_cast<int>(status), outside, static_cast<int>(expected_status), expected_outside);
            return false;
        }
        const kernels::CoverageView view = scratch.view();
        if (status == kernels::GeneratorStatus::written) {
            if (view.left != bounds.fLeft || view.top != bounds.fTop || view.width != bounds.width() ||
                view.height != bounds.height()) {
                std::printf("glyph_coverage case %zu: the view is not the union\n", index);
                return false;
            }
            std::vector<std::uint32_t> combined(area_size(bounds), 0U);
            for (std::size_t glyph = 0U; glyph < count; ++glyph) {
                const kernels::GlyphMask& mask = glyphs[glyph];
                for (std::int32_t y = 0; y < mask.height; ++y) {
                    for (std::int32_t x = 0; x < mask.width; ++x) {
                        const std::int32_t device_x = mask.left + x;
                        const std::int32_t device_y = mask.top + y;
                        if (!bounds.contains(device_x, device_y)) continue;
                        const std::uint32_t c = storage[glyph][static_cast<std::size_t>(y) * mask.row_bytes +
                                                               static_cast<std::size_t>(x)];
                        std::uint32_t& p = combined[static_cast<std::size_t>(device_y - bounds.fTop) *
                                                        static_cast<std::size_t>(bounds.width()) +
                                                    static_cast<std::size_t>(device_x - bounds.fLeft)];
                        p = c + p * (255U - c) / 255U;
                    }
                }
            }
            for (std::int32_t y = bounds.fTop; y < bounds.fBottom; ++y) {
                for (std::int32_t x = bounds.fLeft; x < bounds.fRight; ++x) {
                    const std::uint32_t expected = combined[static_cast<std::size_t>(y - bounds.fTop) *
                                                                static_cast<std::size_t>(bounds.width()) +
                                                            static_cast<std::size_t>(x - bounds.fLeft)];
                    const std::uint32_t found = view_coverage(view, x, y);
                    if (expected != found) {
                        std::printf("glyph_coverage case %zu: pixel (%d, %d): expected %u, found %u\n", index, x, y,
                                    expected, found);
                        return false;
                    }
                }
            }
        }
        if (!same_on_two_threads("glyph_coverage", index, job, status, packed_view(view))) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Refusals: scratch too small, invalid inputs, nothing written.

bool check_refusals() {
    const kernels::DeviceMap map = kernels::identity_map();
    const SkIRect area = SkIRect::MakeXYWH(0, 0, 16, 16);
    const SkRRect rrect = SkRRect::MakeRectXY(SkRect::MakeXYWH(2.0F, 2.0F, 10.0F, 10.0F), 3.0F, 3.0F);
    kernels::CoverageScratch small;
    small.reserve(16U, 2U);
    bool passed = true;
    passed = passed && kernels::rrect_coverage(map, rrect, kernels::Edges::antialiased, area, small) ==
                           kernels::GeneratorStatus::scratch_too_small;
    passed = passed && small.view().pixels.empty();
    SkPathBuilder builder;
    builder.addOval(SkRect::MakeXYWH(1.0F, 1.0F, 3.0F, 3.0F));
    const SkPath oval = builder.detach();
    kernels::CoverageScratch roomy;
    roomy.reserve(area_size(area), 2U);
    passed = passed && kernels::device_path(map, oval, roomy).status == kernels::GeneratorStatus::scratch_too_small;
    passed = passed && kernels::rrect_coverage(map, rrect, kernels::Edges::antialiased, SkIRect::MakeEmpty(), roomy) ==
                           kernels::GeneratorStatus::invalid;
    kernels::DeviceMap broken = map;
    broken.scale_x = std::nanf("");
    passed = passed && kernels::rrect_coverage(broken, rrect, kernels::Edges::antialiased, area, roomy) ==
                           kernels::GeneratorStatus::invalid;
    passed = passed && kernels::stroke_rrect_coverage(map, rrect, -1.0F, area, roomy) ==
                           kernels::GeneratorStatus::invalid;
    passed = passed && kernels::line_coverage(map, SkPoint::Make(3.0F, 3.0F), SkPoint::Make(3.0F, 3.0F), 2.0F,
                                              SkPaint::kButt_Cap, area, roomy) == kernels::GeneratorStatus::nothing;
    const SkRRect far = SkRRect::MakeRectXY(SkRect::MakeXYWH(100.0F, 100.0F, 4.0F, 4.0F), 1.0F, 1.0F);
    passed = passed && kernels::rrect_coverage(map, far, kernels::Edges::antialiased, area, roomy) ==
                           kernels::GeneratorStatus::nothing;
    passed = passed && roomy.view().pixels.empty();
    kernels::PreparedStrokeOutline unprepared;
    passed = passed && kernels::device_path(map, unprepared, roomy).status == kernels::GeneratorStatus::invalid;
    kernels::PixelScratch pixels;
    pixels.reserve(8U);
    kernels::PreparedRamp ramp;
    const std::array<SkColor, 2> colours{SK_ColorRED, SK_ColorBLUE};
    passed = passed && ramp.prepare(SkSpan<const SkColor>(colours.data(), colours.size()), SkSpan<const float>(),
                                    kernels::GradientSpread::pad);
    kernels::LinearGradient linear{};
    linear.from = SkPoint::Make(0.0F, 0.0F);
    linear.to = SkPoint::Make(16.0F, 0.0F);
    passed = passed && kernels::gradient_pixels(map, linear, ramp, area, pixels) ==
                           kernels::GeneratorStatus::scratch_too_small;
    pixels.reserve(area_size(area));
    kernels::LinearGradient point{};
    passed = passed && kernels::gradient_pixels(map, point, ramp, area, pixels) == kernels::GeneratorStatus::invalid;
    kernels::PreparedRamp unready;
    passed = passed && kernels::gradient_pixels(map, linear, unready, area, pixels) ==
                           kernels::GeneratorStatus::invalid;
    kernels::PreparedShader no_shader;
    passed = passed && kernels::shader_pixels(map, no_shader, area, pixels) == kernels::GeneratorStatus::invalid;
    passed = passed && !kernels::blur_margin(std::nanf("")).has_value() && !kernels::blur_margin(2000.0F).has_value();
    passed = passed && kernels::blur_margin(0.0F) == std::optional<std::int32_t>(0);
    const std::array<std::uint8_t, 16> block{};
    kernels::CoverageView source{};
    source.pixels = std::span<const std::uint8_t>(block.data(), block.size());
    source.row_bytes = 4U;
    source.width = 4;
    source.height = 4;
    kernels::BlurScratch blur;
    blur.reserve(16U, 4);
    passed = passed && kernels::blur_coverage(source, 3.0F, blur) == kernels::GeneratorStatus::scratch_too_small;
    source.height = 5;
    blur.reserve(4096U, 64);
    passed = passed && kernels::blur_coverage(source, 3.0F, blur) == kernels::GeneratorStatus::invalid;
    kernels::GlyphMask short_mask{};
    short_mask.pixels = std::span<const std::uint8_t>(block.data(), block.size());
    short_mask.row_bytes = 4U;
    short_mask.width = 4;
    short_mask.height = 5;
    std::uint32_t outside = 7U;
    passed = passed && kernels::glyph_coverage(SkSpan<const kernels::GlyphMask>(&short_mask, 1U), std::nullopt, roomy,
                                               outside) == kernels::GeneratorStatus::invalid;
    if (!passed) std::puts("refusals: a generator accepted what it must refuse");
    return passed;
}

// The device boundary, as a class: whatever a source holds, no point a
// converter takes is non-finite or beyond device_coordinate_limit once
// mapped. Finite source points that the map sends to infinity (the SVG
// chain of the 2026-12-20 audit, R-005), points just past the limit, and
// shapes of every kind that reach the converters through a DevicePath
// (paths, stroke outlines, rings) are refused; points just inside it are
// taken.
bool check_device_limits() {
    const SkIRect area = SkIRect::MakeXYWH(1000, 0, 64, 64);
    kernels::CoverageScratch scratch;
    scratch.reserve(area_size(area), 16U);
    kernels::DeviceMap doubled = kernels::identity_map();
    doubled.scale_x = 2.0F;
    doubled.scale_y = 2.0F;
    doubled.translate_x = 1000.0F;
    const float limit = static_cast<float>(kernels::device_coordinate_limit);
    bool passed = true;
    // Finite in its own space, infinite on the device: a vertex at the
    // bottom and one at the top, as either order reaches the edge clipper.
    const std::array<std::array<SkPoint, 3>, 2> unbounded{{
        {SkPoint::Make(40.0F, 10.0F), SkPoint::Make(35.0F, 3e38F), SkPoint::Make(30.0F, 10.0F)},
        {SkPoint::Make(0.0F, 0.0F), SkPoint::Make(5.0F, -3e38F), SkPoint::Make(10.0F, 0.0F)},
    }};
    for (const std::array<SkPoint, 3>& corners : unbounded) {
        const SkPath path = SkPathBuilder().addPolygon(corners, true).detach();
        passed = passed && kernels::device_path(doubled, path, scratch).status == kernels::GeneratorStatus::invalid;
    }
    // Just past the limit and just inside it, after the map.
    const float half = limit * 0.5F;
    const std::array<float, 2> reaches{half * 1.001F, half * 0.999F};
    for (std::size_t index = 0U; index < reaches.size(); ++index) {
        const std::array<SkPoint, 3> corners{SkPoint::Make(0.0F, 0.0F), SkPoint::Make(10.0F, reaches[index]),
                                             SkPoint::Make(20.0F, 0.0F)};
        const SkPath path = SkPathBuilder().addPolygon(corners, true).detach();
        const kernels::GeneratorStatus wanted =
            index == 0U ? kernels::GeneratorStatus::invalid : kernels::GeneratorStatus::written;
        passed = passed && kernels::device_path(doubled, path, scratch).status == wanted;
    }
    // A stroke outline the map sends past the limit.
    kernels::PreparedStroke stroke;
    passed = passed && stroke.prepare(SK_ColorWHITE, 2.0F, SkPaint::kMiter_Join, SkPaint::kButt_Cap, 4.0F,
                                      SkSpan<const float>(), 0.0F);
    const SkPath line = SkPath::Line(SkPoint::Make(0.0F, 0.0F), SkPoint::Make(0.0F, half * 1.001F));
    kernels::PreparedStrokeOutline outline;
    passed = passed && outline.prepare(line, stroke, 2.0F);
    kernels::CoverageScratch roomy;
    roomy.reserve(area_size(area), static_cast<std::size_t>(outline.outline().countPoints()));
    passed = passed && kernels::device_path(doubled, outline, roomy).status == kernels::GeneratorStatus::invalid;
    // A ring the map sends past the limit, with and without its inner edge.
    const SkRRect outer = SkRRect::MakeRectXY(SkRect::MakeLTRB(0.0F, 0.0F, 30.0F, half * 1.001F), 4.0F, 4.0F);
    const SkRRect inner = SkRRect::MakeRectXY(SkRect::MakeLTRB(2.0F, 2.0F, 28.0F, 20.0F), 2.0F, 2.0F);
    passed = passed && kernels::drrect_coverage(doubled, outer, inner, area, roomy) ==
                           kernels::GeneratorStatus::invalid;
    passed = passed && kernels::drrect_coverage(doubled, outer, SkRRect(), area, roomy) ==
                           kernels::GeneratorStatus::invalid;
    // A rounded rectangle, a stroked line and a hairline past the limit, and
    // each just inside it (the controls: taken).
    for (std::size_t index = 0U; index < reaches.size(); ++index) {
        const SkRRect tall = SkRRect::MakeRectXY(SkRect::MakeLTRB(0.0F, 0.0F, 30.0F, reaches[index]), 4.0F, 4.0F);
        const kernels::GeneratorStatus rounded =
            kernels::rrect_coverage(doubled, tall, kernels::Edges::antialiased, area, roomy);
        passed = passed && (index == 0U ? rounded == kernels::GeneratorStatus::invalid
                                        : rounded != kernels::GeneratorStatus::invalid);
        const SkPoint from = SkPoint::Make(0.0F, 0.0F);
        const SkPoint to = SkPoint::Make(0.0F, reaches[index]);
        const kernels::GeneratorStatus stroked =
            kernels::line_coverage(doubled, from, to, 2.0F, SkPaint::kButt_Cap, area, roomy);
        passed = passed && (index == 0U ? stroked == kernels::GeneratorStatus::invalid
                                        : stroked != kernels::GeneratorStatus::invalid);
        const kernels::GeneratorStatus hairline =
            kernels::line_coverage(doubled, from, to, 0.0F, SkPaint::kButt_Cap, area, roomy);
        passed = passed && (index == 0U ? hairline == kernels::GeneratorStatus::invalid
                                        : hairline != kernels::GeneratorStatus::invalid);
    }
    if (!passed) std::puts("device limits: a converter was handed a point past the device limit");
    return passed;
}

}  // namespace

int main() {
    SkGraphics::Init();
    corpus::Sequence sequence;
    const bool passed = check_refusals() && check_device_limits() && check_rrect(sequence) && check_drrect(sequence) &&
                        check_whole_rows(sequence) &&
                        check_stroke_rrect(sequence) && check_line(sequence) && check_path(sequence) &&
                        check_stroke(sequence) && check_ramp_table() && check_gradient(sequence) &&
                        check_shader(sequence) && check_apply_coverage(sequence) && check_blur(sequence) &&
                        check_glyph_origin() && check_glyph(sequence);
    if (!passed) return 1;
    std::puts("generators: every case matches its reference, on one thread and on two");
    return 0;
}
