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
// Candidate only: the reference profile has no kernels.

#include "stx_skia/draw_kernels.hpp"

#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkSurface.h"
#include "include/effects/SkGradient.h"
#include "include/core/SkGraphics.h"

#include "differential_corpus.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
    placement.clip_rect = SkRect::MakeLTRB(left, top, left + uniform(sequence, 2.0F, limit_x),
                                           top + uniform(sequence, 2.0F, limit_y));
    const float radius = uniform(sequence, 0.0F, 12.0F);
    const SkRect rounded = SkRect::MakeXYWH(uniform(sequence, -1.0F, limit_x * 0.3F),
                                            uniform(sequence, -1.0F, limit_y * 0.3F),
                                            uniform(sequence, 4.0F, limit_x), uniform(sequence, 4.0F, limit_y));
    placement.clip_rounded = SkRRect::MakeRectXY(rounded, radius, radius);
    const SkIRect first = SkIRect::MakeXYWH(static_cast<std::int32_t>(sequence.pick(20U)),
                                            static_cast<std::int32_t>(sequence.pick(20U)),
                                            static_cast<std::int32_t>(10U + sequence.pick(40U)),
                                            static_cast<std::int32_t>(6U + sequence.pick(30U)));
    const SkIRect second = SkIRect::MakeXYWH(static_cast<std::int32_t>(20U + sequence.pick(40U)),
                                             static_cast<std::int32_t>(10U + sequence.pick(40U)),
                                             static_cast<std::int32_t>(8U + sequence.pick(30U)),
                                             static_cast<std::int32_t>(8U + sequence.pick(20U)));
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
        const SkRRect inner =
            inner_rect.isEmpty() ? SkRRect() : SkRRect::MakeRectXY(inner_rect, uniform(sequence, 0.0F, 4.0F),
                                                                   uniform(sequence, 0.0F, 4.0F));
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
        const SkIRect device = SkIRect::MakeXYWH(static_cast<std::int32_t>(sequence.pick(80U)) - 8,
                                                 static_cast<std::int32_t>(sequence.pick(60U)) - 8,
                                                 static_cast<std::int32_t>(sequence.pick(80U)),
                                                 static_cast<std::int32_t>(sequence.pick(60U)));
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

}  // namespace

int main() {
    SkGraphics::Init();
    Scene scene;
    corpus::Sequence sequence;
    const bool passed = check_fill_rect(scene, sequence) && check_fill_rrect(scene, sequence) &&
                        check_fill_drrect(scene, sequence) && check_fill_path(scene, sequence) &&
                        check_strokes(scene, sequence) && check_stroke_path(scene, sequence) &&
                        check_shaded(scene, sequence) && check_clear(scene, sequence);
    if (!passed) return 1;
    std::puts("draw kernels: every case matches the canvas byte for byte");
    return 0;
}
