// stx_skia's drawing kernels (include/stx_skia/draw_kernels.hpp): each one
// repeats what SkCanvas and SkBitmapDevice do around one skcpu::Draw call
// (src/core/SkCanvas.cpp, src/core/SkBitmapDevice.cpp), with the caller's
// target, map and clip in place of the canvas's state. Where this file says
// "as the canvas", it names the function it follows.

#include "stx_skia/draw_kernels.hpp"

#include "include/core/SkColorSpace.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkPathTypes.h"
#include "include/effects/SkDashPathEffect.h"
#include "src/core/SkDraw.h"
#include "src/core/SkMatrixPriv.h"
#include "src/core/SkRasterClip.h"
#include "src/core/SkScan.h"

#include <cstring>
#include <limits>
#include <utility>

namespace stx_skia::kernels {

// The canvas's internal state for one prepared clip: the raster clip the
// canvas's clip stack would hold, the target's bounds it started from, and
// whether antialiasing is off for this target (SkRasterClipStack::finalAA).
struct PreparedClip::State {
    SkRasterClip clip;
    SkIRect root{};
    bool disable_antialias{};
};

namespace {

// SkDrawTiler's largest untiled side (SkBitmapDevice.cpp, kMaxDim).
constexpr std::int32_t largest_untiled_side = 8192 - 1;

SkImageInfo target_info(const std::int32_t width, const std::int32_t height) {
    const SkImageInfo info =
        SkImageInfo::Make(width, height, kBGRA_8888_SkColorType, kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    return info;
}

SkM44 m44_of(const DeviceMap& map) noexcept {
    // Row-major: the canvas's matrix after preScale and preTranslate from the
    // identity has no other non-zero entries.
    const SkM44 m(map.scale_x, 0.0F, 0.0F, map.translate_x,
                  0.0F, map.scale_y, 0.0F, map.translate_y,
                  0.0F, 0.0F, 1.0F, 0.0F,
                  0.0F, 0.0F, 0.0F, 1.0F);
    return m;
}

DeviceMap map_of(const SkM44& m) noexcept {
    DeviceMap map{};
    map.scale_x = m.rc(0, 0);
    map.scale_y = m.rc(1, 1);
    map.translate_x = m.rc(0, 3);
    map.translate_y = m.rc(1, 3);
    return map;
}

// Whether `m` is a scale and translation in x and y with the identity in z
// and no perspective, as m44_of builds.
bool scale_translate_m44(const SkM44& m) noexcept {
    const bool plane = m.rc(0, 1) == 0.0F && m.rc(1, 0) == 0.0F && m.rc(0, 2) == 0.0F && m.rc(1, 2) == 0.0F;
    const bool depth = m.rc(2, 0) == 0.0F && m.rc(2, 1) == 0.0F && m.rc(2, 2) == 1.0F && m.rc(2, 3) == 0.0F;
    const bool affine = m.rc(3, 0) == 0.0F && m.rc(3, 1) == 0.0F && m.rc(3, 2) == 0.0F && m.rc(3, 3) == 1.0F;
    const bool result = plane && depth && affine;
    return result;
}

// The raster clip a kernel draws under: the prepared clip's, or `storage`
// set to the clip rectangle within the target (the canvas's root clip
// intersected with that rectangle, a region of one rectangle: no
// allocation). Borrows `clip` or `storage`.
const SkRasterClip& resolved_clip(const KernelTarget& target, const KernelClip& clip, SkRasterClip& storage) {
    if (clip.prepared != nullptr && (*clip.prepared).state() != nullptr) {
        return (*(*clip.prepared).state()).clip;
    }
    SkIRect device = clip.rect;
    if (!device.intersect(target.bounds())) {
        storage.setEmpty();
        return storage;
    }
    storage.setRect(device);
    return storage;
}

// SkCanvas::internalQuickReject then SkCanvas::quickReject: true when the
// canvas would skip the draw. `bounds` is in local coordinates; the canvas
// compares the paint's fast bounds, mapped by its SkM44, with the device clip
// bounds outset by one pixel (fQuickRejectBounds).
bool quick_rejected(const SkM44& m44, const SkRasterClip& clip, const SkRect& bounds, const SkPaint& paint) {
    if (!bounds.isFinite() || paint.nothingToDraw()) return true;
    if (!paint.canComputeFastBounds()) return false;
    if (clip.isEmpty()) return true;
    SkRect storage = bounds;
    const SkRect& fast = paint.computeFastBounds(bounds, &storage);
    SkRect reject_bounds = SkRect::Make(clip.getBounds());
    reject_bounds.outset(1.0F, 1.0F);
    const SkRect device = SkMatrixPriv::MapRect(m44, fast);
    const bool rejected = !device.isFinite() || !device.intersects(reject_bounds);
    return rejected;
}

// The skcpu::Draw SkBitmapDevice's untiled SkDrawTiler builds: the target's
// pixels, the matrix, the clip and the surface properties, with
// SkBlitter::Choose. Borrows all of them.
skcpu::Draw make_draw(const KernelTarget& target, const SkMatrix& matrix, const SkRasterClip& clip) {
    skcpu::Draw draw;
    draw.fDst = target.pixmap();
    draw.fCTM = &matrix;
    draw.fRC = &clip;
    draw.fProps = &target.props();
    return draw;
}

SkPaint solid_paint(const SkColor color, const bool antialias) {
    SkPaint paint;
    paint.setColor(color);
    paint.setAntiAlias(antialias);
    return paint;
}

SkPaint stroke_paint(const SkColor color, const float width) {
    SkPaint paint = solid_paint(color, true);
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(width);
    return paint;
}

// SkCanvas::onDrawRect (the rectangle already sorted by SkCanvas::drawRect)
// then SkBitmapDevice::drawRect.
void canvas_draw_rect(const KernelTarget& target, const DeviceMap& map, const SkRasterClip& clip,
                      const SkRect& sorted, const SkPaint& paint) {
    const SkM44 m44 = m44_of(map);
    if (quick_rejected(m44, clip, sorted, paint)) return;
    const SkMatrix matrix = m44.asM33();
    const skcpu::Draw draw = make_draw(target, matrix, clip);
    draw.drawRect(sorted, paint);
}

// SkCanvas::onDrawOval then SkBitmapDevice::drawOval.
void canvas_draw_oval(const KernelTarget& target, const DeviceMap& map, const SkRasterClip& clip,
                      const SkRect& sorted, const SkPaint& paint) {
    const SkM44 m44 = m44_of(map);
    if (quick_rejected(m44, clip, sorted, paint)) return;
    const SkMatrix matrix = m44.asM33();
    const skcpu::Draw draw = make_draw(target, matrix, clip);
    draw.drawOval(sorted, paint);
}

// SkCanvas::onDrawRRect: a rectangle or an oval goes to the simpler draw.
void canvas_draw_rrect(const KernelTarget& target, const DeviceMap& map, const SkRasterClip& clip,
                       const SkRRect& rrect, const SkPaint& paint) {
    const SkRect& bounds = rrect.getBounds();
    if (rrect.isRect()) {
        canvas_draw_rect(target, map, clip, bounds.makeSorted(), paint);
        return;
    }
    if (rrect.isOval()) {
        canvas_draw_oval(target, map, clip, bounds.makeSorted(), paint);
        return;
    }
    const SkM44 m44 = m44_of(map);
    if (quick_rejected(m44, clip, bounds, paint)) return;
    const SkMatrix matrix = m44.asM33();
    const skcpu::Draw draw = make_draw(target, matrix, clip);
    draw.drawRRect(rrect, paint);
}

// SkCanvas::onDrawPath then SkBitmapDevice::drawPath.
void canvas_draw_path(const KernelTarget& target, const DeviceMap& map, const SkRasterClip& clip,
                      const SkPath& path, const SkPaint& paint) {
    if (!path.isFinite()) return;
    const SkRect& bounds = path.getBounds();
    const SkM44 m44 = m44_of(map);
    const bool inverse = path.isInverseFillType();
    if (!inverse && quick_rejected(m44, clip, bounds, paint)) return;
    const SkMatrix matrix = m44.asM33();
    const skcpu::Draw draw = make_draw(target, matrix, clip);
    if (inverse && bounds.width() <= 0.0F && bounds.height() <= 0.0F) {
        // SkCanvas::internalDrawPaint.
        if (paint.nothingToDraw() || clip.isEmpty()) return;
        draw.drawPaint(paint);
        return;
    }
    draw.drawPath(path, paint, nullptr);
}

}  // namespace

// ---------------------------------------------------------------------------
// The target.

KernelTarget::KernelTarget() noexcept = default;

KernelTarget::KernelTarget(void* const pixels, const std::size_t row_bytes, const std::int32_t width,
                           const std::int32_t height) {
    const bool sized = width > 0 && height > 0 && width <= largest_untiled_side && height <= largest_untiled_side;
    const bool rows = sized && row_bytes >= static_cast<std::size_t>(width) * 4U;
    if (pixels == nullptr || !rows) return;
    pixmap_.reset(target_info(width, height), pixels, row_bytes);
    valid_ = true;
}

KernelTarget::~KernelTarget() = default;
KernelTarget::KernelTarget(const KernelTarget& other) = default;
KernelTarget& KernelTarget::operator=(const KernelTarget& other) = default;
KernelTarget::KernelTarget(KernelTarget&& other) noexcept = default;
KernelTarget& KernelTarget::operator=(KernelTarget&& other) noexcept = default;

bool KernelTarget::valid() const noexcept {
    return valid_;
}

const SkPixmap& KernelTarget::pixmap() const& noexcept {
    return pixmap_;
}

SkIRect KernelTarget::bounds() const noexcept {
    const SkIRect whole = SkIRect::MakeWH(pixmap_.width(), pixmap_.height());
    return whole;
}

const SkSurfaceProps& KernelTarget::props() const& noexcept {
    return props_;
}

// ---------------------------------------------------------------------------
// Maps.

DeviceMap identity_map() noexcept {
    const DeviceMap map{};
    return map;
}

DeviceMap map_scaled(const DeviceMap& map, const float sx, const float sy) noexcept {
    if (sx == 1.0F && sy == 1.0F) return map;
    SkM44 m = m44_of(map);
    m.preScale(sx, sy);
    const DeviceMap result = map_of(m);
    return result;
}

DeviceMap map_translated(const DeviceMap& map, const float dx, const float dy) noexcept {
    if (dx == 0.0F && dy == 0.0F) return map;
    SkM44 m = m44_of(map);
    m.preTranslate(dx, dy);
    const DeviceMap result = map_of(m);
    return result;
}

DeviceMap map_post_translated(const DeviceMap& map, const float dx, const float dy) noexcept {
    SkMatrix matrix = m44_of(map).asM33();
    matrix.postTranslate(dx, dy);
    // SkCanvas::setMatrix(SkMatrix) holds SkM44(matrix).
    const SkM44 m(matrix);
    const DeviceMap result = map_of(m);
    return result;
}

std::optional<DeviceMap> map_concatenated(const DeviceMap& map, const SkMatrix& matrix) noexcept {
    if (matrix.isIdentity()) return map;
    // SkCanvas::concat(SkMatrix) concatenates SkM44(matrix).
    SkM44 m = m44_of(map);
    const SkM44 factor(matrix);
    m.preConcat(factor);
    if (!scale_translate_m44(m)) return std::nullopt;
    const DeviceMap result = map_of(m);
    return result;
}

SkM44 map_m44(const DeviceMap& map) noexcept {
    const SkM44 m = m44_of(map);
    return m;
}

SkMatrix map_matrix(const DeviceMap& map) noexcept {
    const SkMatrix matrix = m44_of(map).asM33();
    return matrix;
}

// ---------------------------------------------------------------------------
// Clips.

PreparedClip::PreparedClip() = default;
PreparedClip::~PreparedClip() = default;
PreparedClip::PreparedClip(PreparedClip&& other) noexcept = default;
PreparedClip& PreparedClip::operator=(PreparedClip&& other) noexcept = default;

void PreparedClip::reset(const KernelTarget& target) {
    if (!state_) state_ = std::make_unique<State>();
    const SkIRect root = target.valid() ? target.bounds() : SkIRect::MakeEmpty();
    (*state_).root = root;
    (*state_).disable_antialias = SkScan::PathRequiresTiling(root);
    (*state_).clip.setRect(root);
}

void PreparedClip::assign(const PreparedClip& other) {
    if (other.state_ == nullptr) {
        state_.reset();
        return;
    }
    if (!state_) state_ = std::make_unique<State>();
    (*state_).clip = (*other.state_).clip;
    (*state_).root = (*other.state_).root;
    (*state_).disable_antialias = (*other.state_).disable_antialias;
}

void PreparedClip::intersect_region(const SkRegion& region) {
    if (!state_) return;
    // SkBitmapDevice::clipRegion: the root device's origin is (0, 0).
    (*state_).clip.op(region, SkClipOp::kIntersect);
}

void PreparedClip::intersect_rect(const DeviceMap& map, const SkRect& rect, const bool antialias) {
    if (!state_ || !rect.isFinite()) return;
    const SkMatrix matrix = map_matrix(map);
    const bool aa = antialias && !(*state_).disable_antialias;
    (*state_).clip.op(rect.makeSorted(), matrix, SkClipOp::kIntersect, aa);
}

void PreparedClip::intersect_rrect(const DeviceMap& map, const SkRRect& rrect, const bool antialias) {
    if (!state_) return;
    const SkMatrix matrix = map_matrix(map);
    const bool aa = antialias && !(*state_).disable_antialias;
    if (rrect.isRect()) {
        (*state_).clip.op(rrect.getBounds(), matrix, SkClipOp::kIntersect, aa);
        return;
    }
    (*state_).clip.op(rrect, matrix, SkClipOp::kIntersect, aa);
}

void PreparedClip::intersect_path(const DeviceMap& map, const SkPath& path, const bool antialias) {
    if (!state_) return;
    const SkMatrix matrix = map_matrix(map);
    const bool aa = antialias && !(*state_).disable_antialias;
    // SkCanvas::clipPath: a rectangle, oval or rounded rectangle under a
    // matrix that keeps rectangles is clipped as one.
    if (!path.isInverseFillType() && matrix.rectStaysRect()) {
        SkRect r = SkRect::MakeEmpty();
        if (path.isRect(&r)) {
            (*state_).clip.op(r, matrix, SkClipOp::kIntersect, aa);
            return;
        }
        SkRRect rrect;
        if (path.isOval(&r)) {
            rrect.setOval(r);
            (*state_).clip.op(rrect, matrix, SkClipOp::kIntersect, aa);
            return;
        }
        if (path.isRRect(&rrect)) {
            (*state_).clip.op(rrect, matrix, SkClipOp::kIntersect, aa);
            return;
        }
    }
    (*state_).clip.op(path, matrix, SkClipOp::kIntersect, aa);
}

SkIRect PreparedClip::bounds() const noexcept {
    if (!state_ || (*state_).clip.isEmpty()) return SkIRect::MakeEmpty();
    const SkIRect result = (*state_).clip.getBounds();
    return result;
}

bool PreparedClip::empty() const noexcept {
    const bool result = !state_ || (*state_).clip.isEmpty();
    return result;
}

bool PreparedClip::is_rect() const noexcept {
    const bool result = state_ != nullptr && (*state_).clip.isBW() && (*state_).clip.isRect();
    return result;
}

const PreparedClip::State* PreparedClip::state() const noexcept {
    return state_.get();
}

KernelClip KernelClip::of_rect(const SkIRect& device) noexcept {
    KernelClip clip{};
    clip.rect = device;
    return clip;
}

KernelClip KernelClip::of_prepared(const PreparedClip& prepared) noexcept {
    KernelClip clip{};
    clip.rect = prepared.bounds();
    clip.prepared = &prepared;
    return clip;
}

SkIRect device_clip_rect(const DeviceMap& map, const SkRect& rect) noexcept {
    // SkCanvas::clipRect ignores a rectangle that is not finite.
    if (!rect.isFinite()) {
        const SkIRect largest = SkIRect::MakeLTRB(std::numeric_limits<std::int32_t>::min(),
                                                  std::numeric_limits<std::int32_t>::min(),
                                                  std::numeric_limits<std::int32_t>::max(),
                                                  std::numeric_limits<std::int32_t>::max());
        return largest;
    }
    // SkRasterClip::op(rect, matrix, op, doAA = false) under a scale and
    // translation: the mapped rectangle, rounded.
    const SkMatrix matrix = map_matrix(map);
    const SkRect device = matrix.mapRect(rect.makeSorted());
    const SkIRect result = device.round();
    return result;
}

// ---------------------------------------------------------------------------
// Solid colours.

void fill_rect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRect& rect,
               const SkColor color, const Edges edges) {
    if (!target.valid()) return;
    const SkPaint paint = solid_paint(color, edges == Edges::antialiased);
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    canvas_draw_rect(target, map, raster_clip, rect.makeSorted(), paint);
}

void fill_rrect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRRect& rrect,
                const SkColor color) {
    if (!target.valid()) return;
    const SkPaint paint = solid_paint(color, true);
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    canvas_draw_rrect(target, map, raster_clip, rrect, paint);
}

void fill_drrect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRRect& outer,
                 const SkRRect& inner, const SkColor color) {
    if (!target.valid()) return;
    const SkPaint paint = solid_paint(color, true);
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    // SkCanvas::drawDRRect.
    if (outer.isEmpty()) return;
    if (inner.isEmpty()) {
        canvas_draw_rrect(target, map, raster_clip, outer, paint);
        return;
    }
    if (!outer.getBounds().contains(inner.getBounds())) return;
    // SkCanvas::onDrawDRRect, then SkDevice::drawDRRect: an even-odd path of
    // the two, drawn by the device (no second quick reject). The path is
    // built on every draw, as the device builds it.
    const SkM44 m44 = m44_of(map);
    if (quick_rejected(m44, raster_clip, outer.getBounds(), paint)) return;
    SkPathBuilder builder;
    builder.addRRect(outer);
    builder.addRRect(inner);
    builder.setFillType(SkPathFillType::kEvenOdd);
    builder.setIsVolatile(true);
    const SkPath path = builder.detach();
    const SkMatrix matrix = m44.asM33();
    const skcpu::Draw draw = make_draw(target, matrix, raster_clip);
    draw.drawPath(path, paint, nullptr);
}

void stroke_rect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRect& rect,
                 const SkColor color, const float width) {
    if (!target.valid()) return;
    const SkPaint paint = stroke_paint(color, width);
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    canvas_draw_rect(target, map, raster_clip, rect.makeSorted(), paint);
}

void stroke_rrect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRRect& rrect,
                  const SkColor color, const float width) {
    if (!target.valid()) return;
    const SkPaint paint = stroke_paint(color, width);
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    canvas_draw_rrect(target, map, raster_clip, rrect, paint);
}

void draw_line(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkPoint from,
               const SkPoint to, const SkColor color, const float width) {
    if (!target.valid()) return;
    // SkCanvas::drawLine -> drawPoints(kLines) -> onDrawPoints: a stroke
    // paint, no quick reject without a mask filter, then the device's
    // drawPoints with no device for the point procedures.
    const SkPaint paint = stroke_paint(color, width);
    if (paint.nothingToDraw()) return;
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    const SkMatrix matrix = map_matrix(map);
    const skcpu::Draw draw = make_draw(target, matrix, raster_clip);
    const SkPoint points[2] = {from, to};
    draw.drawPoints(SkCanvas::kLines_PointMode, SkSpan<const SkPoint>(points, 2), paint, nullptr);
}

void fill_path(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkPath& path,
               const SkColor color, const Edges edges) {
    if (!target.valid()) return;
    const SkPaint paint = solid_paint(color, edges == Edges::antialiased);
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    canvas_draw_path(target, map, raster_clip, path, paint);
}

void clear_transparent(const KernelTarget& target, const SkIRect& device) {
    if (!target.valid()) return;
    SkIRect cleared = device;
    if (!cleared.intersect(target.bounds())) return;
    // SkCanvas::clear(SK_ColorTRANSPARENT) draws the paint in source mode:
    // every covered pixel becomes zero.
    const SkPixmap& pixmap = target.pixmap();
    const std::size_t row_bytes = static_cast<std::size_t>(cleared.width()) * 4U;
    for (std::int32_t y = cleared.top(); y < cleared.bottom(); ++y) {
        void* const row = pixmap.writable_addr(cleared.left(), y);
        std::memset(row, 0, row_bytes);
    }
}

// ---------------------------------------------------------------------------
// Strokes.

PreparedStroke::PreparedStroke() = default;
PreparedStroke::~PreparedStroke() = default;
PreparedStroke::PreparedStroke(PreparedStroke&& other) noexcept = default;
PreparedStroke& PreparedStroke::operator=(PreparedStroke&& other) noexcept = default;

bool PreparedStroke::prepare(const SkColor color, const float width, const SkPaint::Join join,
                             const SkPaint::Cap cap, const float miter_limit, const SkSpan<const float> dashes,
                             const float dash_phase) {
    prepared_ = false;
    SkPaint paint = stroke_paint(color, width);
    paint.setStrokeJoin(join);
    paint.setStrokeMiter(miter_limit);
    paint.setStrokeCap(cap);
    if (!dashes.empty()) {
        SkDashPathEffectResult made = SkDashPathEffect::Make(dashes, dash_phase);
        if (made.rejection != SkDashRejection::kNone) return false;
        paint.setPathEffect(std::move(made.effect));
    }
    paint_ = std::move(paint);
    prepared_ = true;
    return true;
}

bool PreparedStroke::prepared() const noexcept {
    return prepared_;
}

const SkPaint& PreparedStroke::paint() const& noexcept {
    return paint_;
}

void stroke_path(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkPath& path,
                 const PreparedStroke& stroke) {
    if (!target.valid() || !stroke.prepared()) return;
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    canvas_draw_path(target, map, raster_clip, path, stroke.paint());
}

// ---------------------------------------------------------------------------
// Shaders.

PreparedShader::PreparedShader() = default;
PreparedShader::~PreparedShader() = default;
PreparedShader::PreparedShader(PreparedShader&& other) noexcept = default;
PreparedShader& PreparedShader::operator=(PreparedShader&& other) noexcept = default;

void PreparedShader::prepare(sk_sp<SkShader> shader) {
    prepared_ = false;
    if (!shader) {
        antialiased_ = SkPaint();
        hard_ = SkPaint();
        return;
    }
    // An opaque black paint carrying the shader, as SkPaint() with
    // setShader: the shader supplies the colour.
    antialiased_ = SkPaint();
    antialiased_.setAntiAlias(true);
    antialiased_.setShader(shader);
    hard_ = SkPaint();
    hard_.setAntiAlias(false);
    hard_.setShader(std::move(shader));
    prepared_ = true;
}

bool PreparedShader::prepared() const noexcept {
    return prepared_;
}

const SkPaint& PreparedShader::paint(const Edges edges) const& noexcept {
    if (edges == Edges::hard) return hard_;
    return antialiased_;
}

void fill_rect_shaded(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRect& rect,
                      const PreparedShader& shader, const Edges edges) {
    if (!target.valid() || !shader.prepared()) return;
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    canvas_draw_rect(target, map, raster_clip, rect.makeSorted(), shader.paint(edges));
}

}  // namespace stx_skia::kernels
