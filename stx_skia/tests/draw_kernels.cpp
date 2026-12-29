// stx_skia's drawing kernels (include/stx_skia/draw_kernels.hpp) against the
// SkCanvas calls they replace. Each case draws one thing twice over the same
// background: through a raster canvas wrapping the reference pixels, with the
// matrix and clip set by the canvas calls GUI.Forms' Skia adapter makes
// (scale at the frame's start, a damage region, translate, clip_rect, a
// rounded clip), and through the kernel into the candidate pixels with the
// map and clip built from the same values. Every byte must match. The grid
// covers device scales 1, 1.5, 2 and 3, subpixel origins, sizes from under a
// pixel to past the surface, radii, colours with alpha, and four clips: the
// whole surface, a rectangle that cuts, a rectangle then an antialiased
// rounded rectangle, and a two-rectangle damage region then a rectangle.
// A difference prints the kernel, the case, its parameters, the first
// differing pixel and the two values, and fails the program.

#include "stx_skia/draw_kernels.hpp"

#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkSurface.h"
#include "include/core/SkImage.h"
#include "include/core/SkMaskFilter.h"
#include "include/core/SkBlurTypes.h"
#include "include/effects/SkGradient.h"
#include "include/effects/SkShaderMaskFilter.h"
#include "include/core/SkGraphics.h"

#include "differential_corpus.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <vector>

namespace kernels = stx_skia::kernels;

namespace {

constexpr std::int32_t surface_width = 72;
constexpr std::int32_t surface_height = 56;
constexpr std::size_t surface_row_bytes = static_cast<std::size_t>(surface_width) * 4U + 16U;
constexpr std::size_t surface_bytes = surface_row_bytes * static_cast<std::size_t>(surface_height);
constexpr std::size_t cases_per_kernel = 1600U;

constexpr std::array<float, 4> device_scales{1.0F, 1.5F, 2.0F, 3.0F};
constexpr std::array<float, 6> subpixel_phases{0.0F, 0.25F, 0.5F, 0.37F, 0.8F, 1.0F / 3.0F};

enum class ClipKind : std::uint8_t { whole, rect, rounded, region };
constexpr std::array<ClipKind, 4> clip_kinds{ClipKind::whole, ClipKind::rect, ClipKind::rounded, ClipKind::region};

const char* clip_name(const ClipKind kind) {
    switch (kind) {
    case ClipKind::whole: return "whole";
    case ClipKind::rect: return "rect";
    case ClipKind::rounded: return "rect+rounded";
    case ClipKind::region: return "region+rect";
    }
    return "?";
}

// The two pixel buffers of a case: identical backgrounds, the canvas draws
// into `reference`, the kernel into `candidate`. Reused across cases.
struct Scene {
    std::vector<std::uint8_t> reference = std::vector<std::uint8_t>(surface_bytes);
    std::vector<std::uint8_t> candidate = std::vector<std::uint8_t>(surface_bytes);
};

// A premultiplied background: random alpha, each colour at most the alpha;
// the row padding too, so a write past a row's width shows.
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
    std::memcpy(scene.candidate.data(), scene.reference.data(), surface_bytes);
}

float uniform(corpus::Sequence& sequence, const float low, const float high) {
    const float unit = static_cast<float>(sequence.next() >> 8U) / 16777216.0F;
    const float value = low + (high - low) * unit;
    return value;
}

SkColor random_color(corpus::Sequence& sequence) {
    const std::uint32_t random = sequence.next();
    // Opaque, translucent and transparent colours.
    const std::uint32_t pick = random % 4U;
    std::uint32_t alpha = (random >> 8U) & 0xFFU;
    if (pick == 0U) alpha = 0xFFU;
    if (pick == 1U && alpha > 8U) alpha = alpha / 8U;
    const SkColor color = (alpha << 24U) | (sequence.next() & 0x00FFFFFFU);
    return color;
}

// One case's canvas state, in the adapter's order: the frame's scale, a
// damage region (in device pixels), the control's origin, then the clips.
struct Placement {
    float scale{1.0F};
    float origin_x{};
    float origin_y{};
    ClipKind clip{ClipKind::whole};
    SkRect clip_rect{};
    SkRRect clip_rounded{};
    SkRegion region{};
};

Placement random_placement(corpus::Sequence& sequence, const std::size_t index) {
    Placement placement{};
    placement.scale = device_scales[index % device_scales.size()];
    const float phase_x = subpixel_phases[sequence.pick(subpixel_phases.size())];
    const float phase_y = subpixel_phases[sequence.pick(subpixel_phases.size())];
    placement.origin_x = static_cast<float>(sequence.pick(6U)) + phase_x;
    placement.origin_y = static_cast<float>(sequence.pick(6U)) + phase_y;
    placement.clip = clip_kinds[(index / device_scales.size()) % clip_kinds.size()];
    const float limit_x = static_cast<float>(surface_width) / placement.scale;
    const float limit_y = static_cast<float>(surface_height) / placement.scale;
    const float left = uniform(sequence, -2.0F, limit_x * 0.5F);
    const float top = uniform(sequence, -2.0F, limit_y * 0.5F);
    const float clip_width = uniform(sequence, 2.0F, limit_x);
    const float clip_height = uniform(sequence, 2.0F, limit_y);
    placement.clip_rect = SkRect::MakeLTRB(left, top, left + clip_width, top + clip_height);
    const float radius = uniform(sequence, 0.0F, 12.0F);
    const float rounded_x = uniform(sequence, -1.0F, limit_x * 0.3F);
    const float rounded_y = uniform(sequence, -1.0F, limit_y * 0.3F);
    const float rounded_width = uniform(sequence, 4.0F, limit_x);
    const float rounded_height = uniform(sequence, 4.0F, limit_y);
    const SkRect rounded = SkRect::MakeXYWH(rounded_x, rounded_y, rounded_width, rounded_height);
    placement.clip_rounded = SkRRect::MakeRectXY(rounded, radius, radius);
    const std::int32_t first_x = static_cast<std::int32_t>(sequence.pick(20U));
    const std::int32_t first_y = static_cast<std::int32_t>(sequence.pick(20U));
    const std::int32_t first_width = static_cast<std::int32_t>(10U + sequence.pick(40U));
    const std::int32_t first_height = static_cast<std::int32_t>(6U + sequence.pick(30U));
    const SkIRect first = SkIRect::MakeXYWH(first_x, first_y, first_width, first_height);
    const std::int32_t second_x = static_cast<std::int32_t>(20U + sequence.pick(40U));
    const std::int32_t second_y = static_cast<std::int32_t>(10U + sequence.pick(40U));
    const std::int32_t second_width = static_cast<std::int32_t>(8U + sequence.pick(30U));
    const std::int32_t second_height = static_cast<std::int32_t>(8U + sequence.pick(20U));
    const SkIRect second = SkIRect::MakeXYWH(second_x, second_y, second_width, second_height);
    placement.region.setRect(first);
    placement.region.op(second, SkRegion::kUnion_Op);
    return placement;
}

// The canvas, as SkiaRaster sets it: begin_frame's scale (and damage
// region), translate(origin), then the clips.
void place_canvas(SkCanvas& canvas, const Placement& placement) {
    canvas.scale(placement.scale, placement.scale);
    if (placement.clip == ClipKind::region) {
        canvas.resetMatrix();
        canvas.clipRegion(placement.region);
        canvas.scale(placement.scale, placement.scale);
    }
    canvas.translate(placement.origin_x, placement.origin_y);
    if (placement.clip != ClipKind::whole) canvas.clipRect(placement.clip_rect, SkClipOp::kIntersect, false);
    if (placement.clip == ClipKind::rounded) canvas.clipRRect(placement.clip_rounded, SkClipOp::kIntersect, true);
}

kernels::DeviceMap placement_map(const Placement& placement) {
    const kernels::DeviceMap framed = kernels::map_scaled(kernels::identity_map(), placement.scale, placement.scale);
    const kernels::DeviceMap map = kernels::map_translated(framed, placement.origin_x, placement.origin_y);
    return map;
}

// The kernel clip for the placement: a rectangle where the canvas holds one,
// else `prepared`, built by the same clip calls.
kernels::KernelClip placement_clip(const Placement& placement, const kernels::KernelTarget& target,
                                   kernels::PreparedClip& prepared) {
    const kernels::DeviceMap map = placement_map(placement);
    switch (placement.clip) {
    case ClipKind::whole: return kernels::KernelClip::of_rect(target.bounds());
    case ClipKind::rect: return kernels::KernelClip::of_rect(kernels::device_clip_rect(map, placement.clip_rect));
    case ClipKind::rounded:
        prepared.reset(target);
        prepared.intersect_rect(map, placement.clip_rect, false);
        prepared.intersect_rrect(map, placement.clip_rounded, true);
        return kernels::KernelClip::of_prepared(prepared);
    case ClipKind::region:
        prepared.reset(target);
        prepared.intersect_region(placement.region);
        prepared.intersect_rect(map, placement.clip_rect, false);
        return kernels::KernelClip::of_prepared(prepared);
    }
    return kernels::KernelClip::of_rect(target.bounds());
}

// The first byte where the two buffers differ, reported with its pixel.
bool same_pixels(const Scene& scene, const char* kernel, const std::size_t index, const Placement& placement,
                 const char* parameters) {
    for (std::size_t offset = 0U; offset < surface_bytes; ++offset) {
        if (scene.reference[offset] == scene.candidate[offset]) continue;
        const std::size_t y = offset / surface_row_bytes;
        const std::size_t x = (offset % surface_row_bytes) / 4U;
        const std::size_t pixel = y * surface_row_bytes + x * 4U;
        std::printf("%s case %zu differs: scale %g origin (%g, %g) clip %s; %s\n", kernel, index,
                    static_cast<double>(placement.scale), static_cast<double>(placement.origin_x),
                    static_cast<double>(placement.origin_y), clip_name(placement.clip), parameters);
        std::printf("  first at pixel (%zu, %zu): canvas %02x %02x %02x %02x, kernel %02x %02x %02x %02x (BGRA)\n",
                    x, y, scene.reference[pixel], scene.reference[pixel + 1U], scene.reference[pixel + 2U],
                    scene.reference[pixel + 3U], scene.candidate[pixel], scene.candidate[pixel + 1U],
                    scene.candidate[pixel + 2U], scene.candidate[pixel + 3U]);
        return false;
    }
    return true;
}

SkImageInfo surface_info() {
    const SkImageInfo info = SkImageInfo::Make(surface_width, surface_height, kBGRA_8888_SkColorType,
                                               kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    return info;
}

// A rectangle in the placement's local coordinates: from under a pixel to
// past the surface, at any phase, sometimes on whole device pixels (the
// adapter's snapped forms).
SkRect random_rect(corpus::Sequence& sequence, const Placement& placement) {
    const float limit_x = static_cast<float>(surface_width) / placement.scale;
    const float limit_y = static_cast<float>(surface_height) / placement.scale;
    float left = uniform(sequence, -6.0F, limit_x);
    float top = uniform(sequence, -6.0F, limit_y);
    float width = uniform(sequence, 0.0F, limit_x * 0.8F);
    float height = uniform(sequence, 0.0F, limit_y * 0.8F);
    if (sequence.pick(4U) == 0U) width = uniform(sequence, 0.0F, 1.5F);
    if (sequence.pick(3U) == 0U) {
        // Edges on (or within float rounding of) whole device pixels under
        // the placement's map, as the adapter's snapped forms give them.
        const float s = placement.scale;
        const float tx = placement.origin_x * s;
        const float ty = placement.origin_y * s;
        const float right = (std::round((left + width) * s + tx) - tx) / s;
        const float bottom = (std::round((top + height) * s + ty) - ty) / s;
        left = (std::round(left * s + tx) - tx) / s;
        top = (std::round(top * s + ty) - ty) / s;
        width = right - left;
        height = bottom - top;
    }
    const SkRect rect = SkRect::MakeXYWH(left, top, width, height);
    return rect;
}

SkRRect random_rrect(corpus::Sequence& sequence, const SkRect& rect) {
    const float half = std::min(rect.width(), rect.height()) * 0.5F;
    const std::uint32_t pick = static_cast<std::uint32_t>(sequence.pick(5U));
    if (pick == 0U) {
        // Per-corner radii, some square.
        std::array<SkVector, 4> corners{};
        for (SkVector& corner : corners) {
            const float r = sequence.pick(3U) == 0U ? 0.0F : uniform(sequence, 0.0F, half);
            corner = SkVector::Make(r, r);
        }
        SkRRect rrect;
        rrect.setRectRadii(rect, corners.data());
        return rrect;
    }
    const float radius = pick == 1U ? half : uniform(sequence, 0.0F, half);
    const SkRRect rrect = SkRRect::MakeRectXY(rect, radius, radius);
    return rrect;
}

// The scene's two sides for one case.
struct Sides {
    sk_sp<SkSurface> surface;
    kernels::KernelTarget target;
};

Sides make_sides(Scene& scene) {
    Sides sides{};
    sides.surface = SkSurfaces::WrapPixels(surface_info(), scene.reference.data(), surface_row_bytes);
    sides.target = kernels::KernelTarget(scene.candidate.data(), surface_row_bytes, surface_width, surface_height);
    return sides;
}

// ---------------------------------------------------------------------------
// One function per kernel: `count` cases, false at the first difference.

bool check_fill_rect(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    for (std::size_t index = 0U; index < cases_per_kernel; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const SkRect rect = random_rect(sequence, placement);
        const SkColor color = random_color(sequence);
        const bool antialias = sequence.pick(2U) == 0U;
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(antialias);
        canvas.drawRect(rect, paint);
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        kernels::fill_rect(sides.target, placement_map(placement), clip, rect, color,
                           antialias ? kernels::Edges::antialiased : kernels::Edges::hard);
        char parameters[160];
        std::snprintf(parameters, sizeof(parameters), "rect (%g, %g, %g, %g) colour %08x aa %d",
                      static_cast<double>(rect.left()), static_cast<double>(rect.top()),
                      static_cast<double>(rect.right()), static_cast<double>(rect.bottom()), color, antialias ? 1 : 0);
        if (!same_pixels(scene, "fill_rect", index, placement, parameters)) return false;
    }
    return true;
}

// fill_rrect in both of the adapter's forms: device space (save,
// resetMatrix, drawRRect, restore) against the identity map, and local
// space under the placement's map.
bool check_fill_rrect(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    for (std::size_t index = 0U; index < cases_per_kernel; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const bool device_space = sequence.pick(2U) == 0U;
        SkRect rect = random_rect(sequence, placement);
        if (device_space) rect = kernels::map_matrix(placement_map(placement)).mapRect(rect);
        const SkRRect rrect = random_rrect(sequence, rect);
        const SkColor color = random_color(sequence);
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(true);
        if (device_space) {
            canvas.save();
            canvas.resetMatrix();
            canvas.drawRRect(rrect, paint);
            canvas.restore();
        } else {
            canvas.drawRRect(rrect, paint);
        }
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        const kernels::DeviceMap map = device_space ? kernels::identity_map() : placement_map(placement);
        kernels::fill_rrect(sides.target, map, clip, rrect, color);
        char parameters[160];
        std::snprintf(parameters, sizeof(parameters), "rrect (%g, %g, %g, %g) radius %g colour %08x device %d",
                      static_cast<double>(rect.left()), static_cast<double>(rect.top()),
                      static_cast<double>(rect.right()), static_cast<double>(rect.bottom()),
                      static_cast<double>(rrect.getSimpleRadii().x()), color, device_space ? 1 : 0);
        if (!same_pixels(scene, "fill_rrect", index, placement, parameters)) return false;
    }
    return true;
}

// The adapter's snapped rounded stroke: drawDRRect of the outer and inner
// rings in device space; an empty inner draws the outer alone.
bool check_fill_drrect(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    for (std::size_t index = 0U; index < cases_per_kernel; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const SkMatrix matrix = kernels::map_matrix(placement_map(placement));
        const SkRect outer_rect = matrix.mapRect(random_rect(sequence, placement)).makeOutset(1.0F, 1.0F);
        const float inset = uniform(sequence, 0.0F, 6.0F);
        SkRect inner_rect = outer_rect.makeInset(inset, inset);
        if (sequence.pick(8U) == 0U || inner_rect.isEmpty()) inner_rect = SkRect::MakeEmpty();
        const SkRRect outer = random_rrect(sequence, outer_rect);
        SkRRect inner{};
        if (!inner_rect.isEmpty()) {
            const float radius_x = uniform(sequence, 0.0F, 4.0F);
            const float radius_y = uniform(sequence, 0.0F, 4.0F);
            inner = SkRRect::MakeRectXY(inner_rect, radius_x, radius_y);
        }
        const SkColor color = random_color(sequence);
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(true);
        canvas.save();
        canvas.resetMatrix();
        if (inner.isEmpty()) {
            canvas.drawRRect(outer, paint);
        } else {
            canvas.drawDRRect(outer, inner, paint);
        }
        canvas.restore();
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        kernels::fill_drrect(sides.target, kernels::identity_map(), clip, outer, inner, color);
        char parameters[200];
        std::snprintf(parameters, sizeof(parameters), "outer (%g, %g, %g, %g) inset %g colour %08x",
                      static_cast<double>(outer_rect.left()), static_cast<double>(outer_rect.top()),
                      static_cast<double>(outer_rect.right()), static_cast<double>(outer_rect.bottom()),
                      static_cast<double>(inset), color);
        if (!same_pixels(scene, "fill_drrect", index, placement, parameters)) return false;
    }
    return true;
}

// The adapter's snapped stroke_rect: an even-odd ring of two rectangles
// filled without antialiasing (and, for the other paths, with it).
bool check_fill_path(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    for (std::size_t index = 0U; index < cases_per_kernel; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const SkRect outer = random_rect(sequence, placement);
        const float inset = uniform(sequence, 0.0F, 3.0F);
        const SkRect inner = outer.makeInset(inset, inset);
        const std::uint32_t shape = static_cast<std::uint32_t>(sequence.pick(3U));
        SkPathBuilder builder(shape == 2U ? SkPathFillType::kWinding : SkPathFillType::kEvenOdd);
        builder.addRect(outer);
        if (shape == 0U && !inner.isEmpty()) builder.addRect(inner);
        if (shape == 1U) builder.addOval(inner.isEmpty() ? outer : inner);
        if (shape == 2U) {
            builder.moveTo(outer.left(), outer.bottom());
            builder.quadTo(outer.centerX(), outer.top() - 10.0F, outer.right(), outer.bottom());
            builder.close();
        }
        const SkPath path = builder.detach();
        const SkColor color = random_color(sequence);
        const bool antialias = shape != 0U || sequence.pick(4U) == 0U;
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(antialias);
        canvas.drawPath(path, paint);
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        kernels::fill_path(sides.target, placement_map(placement), clip, path, color,
                           antialias ? kernels::Edges::antialiased : kernels::Edges::hard);
        char parameters[200];
        std::snprintf(parameters, sizeof(parameters), "shape %u outer (%g, %g, %g, %g) inset %g colour %08x aa %d",
                      shape, static_cast<double>(outer.left()), static_cast<double>(outer.top()),
                      static_cast<double>(outer.right()), static_cast<double>(outer.bottom()),
                      static_cast<double>(inset), color, antialias ? 1 : 0);
        if (!same_pixels(scene, "fill_path", index, placement, parameters)) return false;
    }
    return true;
}

// The adapter's unsnapped strokes: drawRect and drawRRect with a stroke
// paint, and drawLine.
bool check_strokes(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    for (std::size_t index = 0U; index < cases_per_kernel; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const SkRect rect = random_rect(sequence, placement);
        const SkRRect rrect = random_rrect(sequence, rect);
        const float width = sequence.pick(4U) == 0U ? uniform(sequence, 0.0F, 1.0F) : uniform(sequence, 0.0F, 6.0F);
        const SkColor color = random_color(sequence);
        const std::uint32_t kind = static_cast<std::uint32_t>(sequence.pick(3U));
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(true);
        paint.setStyle(SkPaint::kStroke_Style);
        paint.setStrokeWidth(width);
        const SkPoint from = SkPoint::Make(rect.left(), rect.top());
        const SkPoint to = SkPoint::Make(rect.right(), sequence.pick(2U) == 0U ? rect.top() : rect.bottom());
        if (kind == 0U) canvas.drawRect(rect, paint);
        if (kind == 1U) canvas.drawRRect(rrect, paint);
        if (kind == 2U) canvas.drawLine(from.x(), from.y(), to.x(), to.y(), paint);
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        const kernels::DeviceMap map = placement_map(placement);
        if (kind == 0U) kernels::stroke_rect(sides.target, map, clip, rect, color, width);
        if (kind == 1U) kernels::stroke_rrect(sides.target, map, clip, rrect, color, width);
        if (kind == 2U) kernels::draw_line(sides.target, map, clip, from, to, color, width);
        char parameters[200];
        std::snprintf(parameters, sizeof(parameters), "kind %u rect (%g, %g, %g, %g) width %g colour %08x", kind,
                      static_cast<double>(rect.left()), static_cast<double>(rect.top()),
                      static_cast<double>(rect.right()), static_cast<double>(rect.bottom()),
                      static_cast<double>(width), color);
        if (!same_pixels(scene, "stroke", index, placement, parameters)) return false;
    }
    return true;
}

// stroke_path with joins, caps and dashes.
bool check_stroke_path(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    const std::array<SkPaint::Join, 3> joins{SkPaint::kMiter_Join, SkPaint::kRound_Join, SkPaint::kBevel_Join};
    const std::array<SkPaint::Cap, 3> caps{SkPaint::kButt_Cap, SkPaint::kRound_Cap, SkPaint::kSquare_Cap};
    for (std::size_t index = 0U; index < cases_per_kernel; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const SkRect rect = random_rect(sequence, placement);
        SkPathBuilder builder;
        builder.moveTo(rect.left(), rect.top());
        builder.lineTo(rect.right(), rect.centerY());
        builder.cubicTo(rect.centerX(), rect.bottom(), rect.left(), rect.bottom(), rect.left(), rect.centerY());
        if (sequence.pick(2U) == 0U) builder.close();
        const SkPath path = builder.detach();
        const SkColor color = random_color(sequence);
        const float width = uniform(sequence, 0.0F, 5.0F);
        const SkPaint::Join join = joins[sequence.pick(joins.size())];
        const SkPaint::Cap cap = caps[sequence.pick(caps.size())];
        const float miter = uniform(sequence, 1.0F, 8.0F);
        const std::array<float, 2> dashes{uniform(sequence, 0.5F, 6.0F), uniform(sequence, 0.5F, 6.0F)};
        const bool dashed = sequence.pick(3U) == 0U;
        const float phase = uniform(sequence, 0.0F, 4.0F);
        kernels::PreparedStroke stroke;
        const SkSpan<const float> intervals = dashed ? SkSpan<const float>(dashes.data(), dashes.size())
                                                     : SkSpan<const float>();
        if (!stroke.prepare(color, width, join, cap, miter, intervals, phase)) {
            std::printf("stroke_path case %zu: the stroke was refused\n", index);
            return false;
        }
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        canvas.drawPath(path, stroke.paint());
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        kernels::stroke_path(sides.target, placement_map(placement), clip, path, stroke);
        char parameters[200];
        std::snprintf(parameters, sizeof(parameters), "rect (%g, %g, %g, %g) width %g dashed %d colour %08x",
                      static_cast<double>(rect.left()), static_cast<double>(rect.top()),
                      static_cast<double>(rect.right()), static_cast<double>(rect.bottom()),
                      static_cast<double>(width), dashed ? 1 : 0, color);
        if (!same_pixels(scene, "stroke_path", index, placement, parameters)) return false;
    }
    return true;
}

// Linear and radial gradients as the adapter makes them (premultiplied sRGB
// interpolation over sRGB stops), drawn over a rectangle; the radial one
// under the adapter's clip to the box, translate to its centre and scale to
// its radii.
bool check_shaded(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    kernels::PreparedClip box_clip;
    const std::array<SkTileMode, 3> tiles{SkTileMode::kClamp, SkTileMode::kRepeat, SkTileMode::kMirror};
    for (std::size_t index = 0U; index < cases_per_kernel; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const SkRect rect = random_rect(sequence, placement);
        std::array<SkColor4f, 3> colors{};
        for (SkColor4f& color : colors) color = SkColor4f::FromColor(random_color(sequence));
        const std::array<float, 3> positions{0.0F, uniform(sequence, 0.0F, 1.0F), 1.0F};
        const SkTileMode tile = tiles[sequence.pick(tiles.size())];
        const SkGradient::Colors stops(SkSpan<const SkColor4f>(colors.data(), colors.size()),
                                       SkSpan<const float>(positions.data(), positions.size()), tile,
                                       SkColorSpace::MakeSRGB());
        SkGradient::Interpolation interpolation;
        interpolation.fInPremul = SkGradient::Interpolation::InPremul::kYes;
        interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kSRGB;
        const SkGradient gradient(stops, interpolation);
        const bool radial = sequence.pick(2U) == 0U;
        const bool antialias = sequence.pick(2U) == 0U;
        const kernels::Edges edges = antialias ? kernels::Edges::antialiased : kernels::Edges::hard;
        SkGradientShaderResult made{};
        if (radial) {
            made = SkShaders::RadialGradient({0.0F, 0.0F}, 1.0F, gradient);
        } else {
            const SkPoint points[2]{{rect.left(), rect.top()}, {rect.right() + 1.0F, rect.bottom()}};
            made = SkShaders::LinearGradient(points, gradient);
        }
        if (made.rejection != SkGradientRejection::kNone) continue;
        kernels::PreparedShader shader;
        shader.prepare(made.shader);
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        const kernels::DeviceMap map = placement_map(placement);
        kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        char parameters[200];
        std::snprintf(parameters, sizeof(parameters), "radial %d rect (%g, %g, %g, %g) aa %d", radial ? 1 : 0,
                      static_cast<double>(rect.left()), static_cast<double>(rect.top()),
                      static_cast<double>(rect.right()), static_cast<double>(rect.bottom()), antialias ? 1 : 0);
        if (!radial) {
            canvas.drawRect(rect, shader.paint(edges));
            kernels::fill_rect_shaded(sides.target, map, clip, rect, shader, edges);
            if (!same_pixels(scene, "fill_rect_shaded", index, placement, parameters)) return false;
            continue;
        }
        const SkPoint center = SkPoint::Make(rect.centerX(), rect.centerY());
        const SkVector radii = SkVector::Make(std::max(0.5F, rect.width() * 0.6F), std::max(0.5F, rect.height() * 0.4F));
        const SkRect unit = SkRect::MakeLTRB((rect.left() - center.x()) / radii.x(), (rect.top() - center.y()) / radii.y(),
                                             (rect.right() - center.x()) / radii.x(),
                                             (rect.bottom() - center.y()) / radii.y());
        canvas.save();
        canvas.clipRect(rect, SkClipOp::kIntersect, antialias);
        canvas.translate(center.x(), center.y());
        canvas.scale(radii.x(), radii.y());
        canvas.drawRect(unit, shader.paint(kernels::Edges::antialiased));
        canvas.restore();
        // The box clip on top of the placement's clip, as the canvas adds it.
        box_clip.reset(sides.target);
        if (clip.prepared != nullptr) box_clip.assign(*clip.prepared);
        else box_clip.intersect_region(SkRegion(clip.rect));
        box_clip.intersect_rect(map, rect, antialias);
        clip = kernels::KernelClip::of_prepared(box_clip);
        const kernels::DeviceMap unit_map = kernels::map_scaled(kernels::map_translated(map, center.x(), center.y()),
                                                                radii.x(), radii.y());
        kernels::fill_rect_shaded(sides.target, unit_map, clip, unit, shader, kernels::Edges::antialiased);
        if (!same_pixels(scene, "fill_rect_shaded radial", index, placement, parameters)) return false;
    }
    return true;
}

// clear_transparent against SkCanvas::clear(transparent) under a device
// rectangle clip.
bool check_clear(Scene& scene, corpus::Sequence& sequence) {
    for (std::size_t index = 0U; index < cases_per_kernel / 8U; ++index) {
        fill_background(scene, sequence);
        const std::int32_t device_x = static_cast<std::int32_t>(sequence.pick(80U)) - 8;
        const std::int32_t device_y = static_cast<std::int32_t>(sequence.pick(60U)) - 8;
        const std::int32_t device_width = static_cast<std::int32_t>(sequence.pick(80U));
        const std::int32_t device_height = static_cast<std::int32_t>(sequence.pick(60U));
        const SkIRect device = SkIRect::MakeXYWH(device_x, device_y, device_width, device_height);
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        canvas.clipRect(SkRect::Make(device), SkClipOp::kIntersect, false);
        canvas.clear(SK_ColorTRANSPARENT);
        kernels::clear_transparent(sides.target, device);
        const Placement placement{};
        if (!same_pixels(scene, "clear_transparent", index, placement, "")) return false;
    }
    return true;
}

// fill_rect_opaque against fill_rect(..., Edges::hard) for opaque colours
// under the whole surface or a cutting rectangle: the caller's rule is
// hard_fill_pixels intersected with the clip rectangle.
bool check_fill_rect_opaque(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip unused;
    for (std::size_t index = 0U; index < cases_per_kernel; ++index) {
        fill_background(scene, sequence);
        Placement placement = random_placement(sequence, index);
        placement.clip = sequence.pick(2U) == 0U ? ClipKind::whole : ClipKind::rect;
        const SkRect rect = random_rect(sequence, placement);
        const SkColor color = random_color(sequence) | 0xFF000000U;
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(false);
        canvas.drawRect(rect, paint);
        const kernels::DeviceMap map = placement_map(placement);
        const kernels::KernelClip clip = placement_clip(placement, sides.target, unused);
        const std::optional<SkIRect> pixels = kernels::hard_fill_pixels(map, rect);
        if (pixels.has_value()) {
            SkIRect device = *pixels;
            if (!device.intersect(clip.rect)) device = SkIRect::MakeEmpty();
            kernels::fill_rect_opaque(sides.target, device, color);
        } else {
            kernels::fill_rect(sides.target, map, clip, rect, color, kernels::Edges::hard);
        }
        char parameters[160];
        std::snprintf(parameters, sizeof(parameters), "rect (%g, %g, %g, %g) colour %08x path %d",
                      static_cast<double>(rect.left()), static_cast<double>(rect.top()),
                      static_cast<double>(rect.right()), static_cast<double>(rect.bottom()), color,
                      pixels.has_value() ? 0 : 1);
        if (!same_pixels(scene, "fill_rect_opaque", index, placement, parameters)) return false;
    }
    return true;
}

// The adapter's draw_box_shadow: drawRRect with a blur mask filter (sigma
// in device pixels), in local space and in device space; rectangles, ovals,
// rounded rectangles with and without a stretchable middle.
bool check_blur_rrect(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    for (std::size_t index = 0U; index < cases_per_kernel / 2U; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const bool device_space = sequence.pick(3U) == 0U;
        SkRect rect = random_rect(sequence, placement);
        if (device_space) rect = kernels::map_matrix(placement_map(placement)).mapRect(rect);
        const std::uint32_t shape = static_cast<std::uint32_t>(sequence.pick(4U));
        SkRRect rrect = random_rrect(sequence, rect);
        if (shape == 0U) rrect = SkRRect::MakeRect(rect);
        if (shape == 1U) rrect = SkRRect::MakeOval(rect);
        const float sigma = uniform(sequence, 0.3F, 8.0F);
        const SkColor color = random_color(sequence);
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(true);
        SkBlurMaskFilterResult blur = SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, sigma, false);
        if (!blur.filter) return false;
        paint.setMaskFilter(std::move(blur.filter));
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        if (device_space) {
            canvas.save();
            canvas.resetMatrix();
        }
        canvas.drawRRect(rrect, paint);
        if (device_space) canvas.restore();
        const kernels::DeviceMap map = device_space ? kernels::identity_map() : placement_map(placement);
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        kernels::PreparedBlur prepared_blur;
        if (!prepared_blur.prepare_rrect(map, rrect, color, sigma)) return false;
        const kernels::KernelStatus status = kernels::blur_rrect(sides.target, map, clip, rrect, prepared_blur);
        char parameters[200];
        std::snprintf(parameters, sizeof(parameters),
                      "shape %u rrect (%g, %g, %g, %g) sigma %g colour %08x device %d route %d", shape,
                      static_cast<double>(rect.left()), static_cast<double>(rect.top()),
                      static_cast<double>(rect.right()), static_cast<double>(rect.bottom()),
                      static_cast<double>(sigma), color, device_space ? 1 : 0,
                      static_cast<int>(prepared_blur.route()));
        if (status != kernels::KernelStatus::drawn) {
            std::printf("blur_rrect case %zu: unprepared; %s\n", index, parameters);
            return false;
        }
        if (!same_pixels(scene, "blur_rrect", index, placement, parameters)) return false;
    }
    return true;
}

// The adapter's draw_inset_box_shadow: under an antialiased rounded clip,
// an even-odd complement (a large rectangle less the hole) drawn with a
// blur; a square hole makes nested rectangles (the nine-patch), a rounded
// one a full mask.
bool check_blur_path(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    kernels::PreparedClip inset_clip;
    for (std::size_t index = 0U; index < cases_per_kernel / 4U; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const SkRect rect = random_rect(sequence, placement).makeOutset(2.0F, 2.0F);
        const float radius = sequence.pick(2U) == 0U ? 0.0F : uniform(sequence, 0.0F, 8.0F);
        const float spread = uniform(sequence, -1.0F, 3.0F);
        const float sigma = uniform(sequence, 0.3F, 6.0F);
        const SkRect hole = SkRect::MakeLTRB(rect.left() + spread + 1.0F, rect.top() + spread,
                                             rect.right() - spread, rect.bottom() - spread + 0.5F);
        const float reach = std::max(rect.width(), rect.height()) + std::abs(spread) + sigma * 6.0F + 2.0F;
        SkPathBuilder builder(SkPathFillType::kEvenOdd);
        builder.addRect(rect.makeOutset(reach, reach));
        if (!hole.isEmpty()) {
            const float hole_radius = std::max(0.0F, radius - spread);
            builder.addRRect(SkRRect::MakeRectXY(hole, hole_radius, hole_radius));
        }
        const SkPath complement = builder.detach();
        const SkRRect clip_shape = SkRRect::MakeRectXY(rect, radius, radius);
        const SkColor color = random_color(sequence);
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(true);
        SkBlurMaskFilterResult blur = SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, sigma, false);
        if (!blur.filter) return false;
        paint.setMaskFilter(std::move(blur.filter));
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        canvas.save();
        canvas.clipRRect(clip_shape, SkClipOp::kIntersect, true);
        canvas.drawPath(complement, paint);
        canvas.restore();
        const kernels::DeviceMap map = placement_map(placement);
        const kernels::KernelClip outer = placement_clip(placement, sides.target, prepared);
        inset_clip.reset(sides.target);
        if (outer.prepared != nullptr) inset_clip.assign(*outer.prepared);
        else inset_clip.intersect_region(SkRegion(outer.rect));
        inset_clip.intersect_rrect(map, clip_shape, true);
        kernels::PreparedBlur prepared_blur;
        if (!prepared_blur.prepare_path(map, complement, color, sigma)) return false;
        const kernels::KernelStatus status = kernels::blur_path(
            sides.target, map, kernels::KernelClip::of_prepared(inset_clip), complement, prepared_blur);
        char parameters[200];
        std::snprintf(parameters, sizeof(parameters),
                      "rect (%g, %g, %g, %g) radius %g spread %g sigma %g colour %08x route %d",
                      static_cast<double>(rect.left()), static_cast<double>(rect.top()),
                      static_cast<double>(rect.right()), static_cast<double>(rect.bottom()),
                      static_cast<double>(radius), static_cast<double>(spread), static_cast<double>(sigma), color,
                      static_cast<int>(prepared_blur.route()));
        if (status != kernels::KernelStatus::drawn) {
            std::printf("blur_path case %zu: unprepared; %s\n", index, parameters);
            return false;
        }
        if (!same_pixels(scene, "blur_path", index, placement, parameters)) return false;
    }
    return true;
}

// The adapter's retained shadow: a kept A8 coverage mask applied through a
// shader mask filter over its whole device rectangle, the matrix reset.
bool check_mask_blit(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    std::vector<std::uint8_t> coverage;
    for (std::size_t index = 0U; index < cases_per_kernel / 2U; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const std::int32_t width = 1 + static_cast<std::int32_t>(sequence.pick(60U));
        const std::int32_t height = 1 + static_cast<std::int32_t>(sequence.pick(50U));
        const std::size_t row_bytes = static_cast<std::size_t>(width) + sequence.pick(5U);
        coverage.assign(row_bytes * static_cast<std::size_t>(height), 0U);
        for (std::uint8_t& value : coverage) {
            const std::uint32_t random = sequence.next();
            value = static_cast<std::uint8_t>(random % 3U == 0U ? 255U : (random >> 8U) & 0xFFU);
        }
        const SkPixmap mask(SkImageInfo::MakeA8(width, height), coverage.data(), row_bytes);
        const sk_sp<SkImage> image = SkImages::RasterFromPixmapCopy(mask);
        if (!image) return false;
        const std::int32_t origin_x = static_cast<std::int32_t>(sequence.pick(90U)) - 20;
        const std::int32_t origin_y = static_cast<std::int32_t>(sequence.pick(70U)) - 20;
        const SkIPoint origin = SkIPoint::Make(origin_x, origin_y);
        const SkColor color = random_color(sequence);
        const SkMatrix placement_matrix = SkMatrix::Translate(static_cast<float>(origin.x()),
                                                              static_cast<float>(origin.y()));
        SkPaint paint;
        paint.setColor(color);
        paint.setAntiAlias(true);
        paint.setMaskFilter(SkShaderMaskFilter::Make((*image).makeShader(SkSamplingOptions(), &placement_matrix)));
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        canvas.save();
        canvas.resetMatrix();
        canvas.drawRect(SkRect::MakeXYWH(static_cast<float>(origin.x()), static_cast<float>(origin.y()),
                                         static_cast<float>(width), static_cast<float>(height)),
                        paint);
        canvas.restore();
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        kernels::mask_blit(sides.target, clip, mask, origin, color);
        char parameters[160];
        std::snprintf(parameters, sizeof(parameters), "mask %dx%d at (%d, %d) colour %08x", width, height, origin.x(),
                      origin.y(), color);
        if (!same_pixels(scene, "mask_blit", index, placement, parameters)) return false;
    }
    return true;
}

// The adapter's image draws: draw_image (drawImageRect of the whole image,
// linear, antialiased, at an alpha) and draw_image_region (a source
// rectangle, nearest or linear, hard edges, strict), at destinations that
// stretch, shrink, or land on whole pixels (the sprite blitter).
bool check_image_rect(Scene& scene, corpus::Sequence& sequence) {
    kernels::PreparedClip prepared;
    std::vector<std::uint8_t> pixels;
    for (std::size_t index = 0U; index < cases_per_kernel / 2U; ++index) {
        fill_background(scene, sequence);
        const Placement placement = random_placement(sequence, index);
        const std::int32_t width = 2 + static_cast<std::int32_t>(sequence.pick(24U));
        const std::int32_t height = 2 + static_cast<std::int32_t>(sequence.pick(20U));
        const std::size_t row_bytes = static_cast<std::size_t>(width) * 4U;
        pixels.assign(row_bytes * static_cast<std::size_t>(height), 0U);
        const bool opaque = sequence.pick(3U) == 0U;
        for (std::size_t offset = 0U; offset + 3U < pixels.size(); offset += 4U) {
            const std::uint32_t random = sequence.next();
            const std::uint8_t alpha = static_cast<std::uint8_t>(opaque ? 255U : (random >> 24U));
            const std::uint32_t limit = static_cast<std::uint32_t>(alpha) + 1U;
            pixels[offset + 0U] = static_cast<std::uint8_t>((random & 0xFFU) % limit);
            pixels[offset + 1U] = static_cast<std::uint8_t>(((random >> 8U) & 0xFFU) % limit);
            pixels[offset + 2U] = static_cast<std::uint8_t>(((random >> 16U) & 0xFFU) % limit);
            pixels[offset + 3U] = alpha;
        }
        const SkImageInfo info = SkImageInfo::Make(width, height, kBGRA_8888_SkColorType, kPremul_SkAlphaType,
                                                   SkColorSpace::MakeSRGB());
        const sk_sp<SkImage> image = SkImages::RasterFromPixmapCopy(SkPixmap(info, pixels.data(), row_bytes));
        if (!image) return false;
        const bool region = sequence.pick(2U) == 0U;
        const bool nearest = region && sequence.pick(2U) == 0U;
        const SkSamplingOptions sampling(nearest ? SkFilterMode::kNearest : SkFilterMode::kLinear);
        SkRect src = SkRect::MakeIWH(width, height);
        if (region) {
            const float left = static_cast<float>(sequence.pick(static_cast<std::size_t>(width - 1)));
            const float top = static_cast<float>(sequence.pick(static_cast<std::size_t>(height - 1)));
            const float nudge = sequence.pick(2U) == 0U ? 0.0F : 0.5F;
            const float right = uniform(sequence, left + 1.0F, static_cast<float>(width));
            const float bottom = uniform(sequence, top + 1.0F, static_cast<float>(height));
            src = SkRect::MakeLTRB(left + nudge, top, right, bottom);
        }
        SkRect dst = random_rect(sequence, placement);
        if (sequence.pick(3U) == 0U) {
            // One image pixel per device pixel at a whole-pixel origin.
            const float s = placement.scale;
            const float tx = placement.origin_x * s;
            const float ty = placement.origin_y * s;
            const float left = (std::round(dst.left() * s + tx) - tx) / s;
            const float top = (std::round(dst.top() * s + ty) - ty) / s;
            dst = SkRect::MakeXYWH(left, top, src.width() / s, src.height() / s);
        }
        const float alpha = sequence.pick(2U) == 0U ? 1.0F : uniform(sequence, 0.05F, 1.0F);
        const bool antialias = !region;
        SkPaint paint;
        paint.setAlphaf(alpha);
        paint.setAntiAlias(antialias);
        Sides sides = make_sides(scene);
        SkCanvas& canvas = *(*sides.surface).getCanvas();
        place_canvas(canvas, placement);
        if (region) {
            canvas.drawImageRect(image.get(), src, dst, sampling, &paint, SkCanvas::kStrict_SrcRectConstraint);
        } else {
            canvas.drawImageRect(image.get(), dst, sampling, &paint);
        }
        kernels::PreparedImage prepared_image;
        const bool made = prepared_image.prepare(*image, src, dst, sampling, alpha, antialias, region);
        const kernels::KernelClip clip = placement_clip(placement, sides.target, prepared);
        if (made) kernels::image_rect(sides.target, placement_map(placement), clip, prepared_image);
        char parameters[200];
        std::snprintf(parameters, sizeof(parameters),
                      "image %dx%d src (%g, %g, %g, %g) dst (%g, %g, %g, %g) region %d nearest %d alpha %g", width,
                      height, static_cast<double>(src.left()), static_cast<double>(src.top()),
                      static_cast<double>(src.right()), static_cast<double>(src.bottom()),
                      static_cast<double>(dst.left()), static_cast<double>(dst.top()),
                      static_cast<double>(dst.right()), static_cast<double>(dst.bottom()), region ? 1 : 0,
                      nearest ? 1 : 0, static_cast<double>(alpha));
        if (!same_pixels(scene, "image_rect", index, placement, parameters)) return false;
    }
    return true;
}

}  // namespace

int main() {
    SkGraphics::Init();
    Scene scene;
    corpus::Sequence sequence;
    const bool passed = check_fill_rect(scene, sequence) && check_fill_rrect(scene, sequence) &&
                        check_fill_drrect(scene, sequence) && check_fill_path(scene, sequence) &&
                        check_strokes(scene, sequence) && check_stroke_path(scene, sequence) &&
                        check_shaded(scene, sequence) && check_clear(scene, sequence) &&
                        check_fill_rect_opaque(scene, sequence) && check_blur_rrect(scene, sequence) &&
                        check_blur_path(scene, sequence) && check_mask_blit(scene, sequence) &&
                        check_image_rect(scene, sequence);
    if (!passed) return 1;
    std::puts("draw kernels: every case matches the canvas byte for byte");
    return 0;
}
