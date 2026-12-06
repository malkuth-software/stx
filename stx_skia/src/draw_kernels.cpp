// stx_skia's drawing kernels (include/stx_skia/draw_kernels.hpp): each one
// repeats what SkCanvas and SkBitmapDevice do around one skcpu::Draw call
// (src/core/SkCanvas.cpp, src/core/SkBitmapDevice.cpp), with the caller's
// target, map and clip in place of the canvas's state. Where this file says
// "as the canvas", it names the function it follows.

#include "stx_skia/draw_kernels.hpp"

#include "include/core/SkBitmap.h"
#include "include/core/SkBlurTypes.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkMaskFilter.h"
#include "include/core/SkTileMode.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkPathTypes.h"
#include "include/effects/SkDashPathEffect.h"
#include "include/private/SkFloatingPoint.h"
#include "src/core/SkArenaAlloc.h"
#include "src/core/SkAutoBlitterChoose.h"
#include "src/core/SkBlitter.h"
#include "src/core/SkDraw.h"
#include "src/core/SkDrawTypes.h"
#include "src/core/SkImageInfoPriv.h"
#include "src/core/SkMask.h"
#include "src/core/SkMaskFilterBase.h"
#include "src/core/SkMatrixUtils.h"
#include "src/core/SkMemset.h"
#include "src/core/SkMipmap.h"
#include "src/core/SkPathData.h"
#include "src/core/SkPathPriv.h"
#include "src/core/SkPathRaw.h"
#include "src/core/SkRectPriv.h"
#include "src/core/SkMatrixPriv.h"
#include "src/core/SkRasterClip.h"
#include "src/core/SkScan.h"
#include "src/image/SkImage_Base.h"
#include "src/image/SkImage_Raster.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

// SkBlitter::Choose's switch to the raster-pipeline blitter for every draw
// (SkBlitter.cpp); only stx_skia's own tests set it.
extern bool gSkForceRasterPipelineBlitter;

namespace stx_skia::kernels {

// The mask filter's nine-patch steps, which SkMaskFilterBase keeps protected
// and lets this class reach (its friend): filterRects and filterRRect split
// into the preparation (the mask, from or into the process-wide mask cache)
// and the draw.
class NinePatchAccess final {
public:
    using NinePatch = SkMaskFilterBase::NinePatch;
    using FilterReturn = SkMaskFilterBase::FilterReturn;

    // filterRectsToNine as filterRects calls it. The clip bounds are not
    // read by the blur's implementation (SkBlurMaskFilterImpl.cpp, "take
    // clipBounds into account" is a TODO there), so none are passed.
    static FilterReturn rects_to_nine(const SkMaskFilterBase& filter, const SkSpan<const SkRect> rects,
                                      const SkMatrix& matrix, std::optional<NinePatch>* patch) {
        const FilterReturn result =
            filter.filterRectsToNine(rects, matrix, SkIRect::MakeEmpty(), patch, nullptr);
        return result;
    }

    // filterRRectToNine as filterRRect calls it (clip bounds unread, as
    // above). The result is returned as made: a nine-patch cannot move.
    static std::optional<NinePatch> rrect_to_nine(const SkMaskFilterBase& filter, const SkRRect& device,
                                                  const SkMatrix& matrix) {
        return filter.filterRRectToNine(device, matrix, SkIRect::MakeEmpty(), nullptr);
    }
};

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
    const std::int32_t width = target.valid() ? target.bounds().width() : 0;
    const std::int32_t height = target.valid() ? target.bounds().height() : 0;
    (*this).reset(width, height);
}

void PreparedClip::reset(const std::int32_t width, const std::int32_t height) {
    if (!state_) state_ = std::make_unique<State>();
    const bool sized = width > 0 && height > 0;
    const SkIRect root = sized ? SkIRect::MakeWH(width, height) : SkIRect::MakeEmpty();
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


// ---------------------------------------------------------------------------
// Opaque hard-edged rectangles.

std::optional<SkIRect> hard_fill_pixels(const DeviceMap& map, const SkRect& rect) noexcept {
    // SkCanvas::drawRect sorts; internalQuickReject skips a rectangle that is
    // not finite.
    const SkRect sorted = rect.makeSorted();
    if (!sorted.isFinite()) return SkIRect::MakeEmpty();
    // skcpu::Draw::drawRect: the two corners mapped and sorted, the draw
    // dropped when too large for the math and filled as a path when a corner
    // leaves SkFixed range.
    const SkMatrix matrix = map_matrix(map);
    const SkPoint corners[2] = {{sorted.fLeft, sorted.fTop}, {sorted.fRight, sorted.fBottom}};
    SkPoint device_corners[2] = {};
    matrix.mapPoints(SkSpan<SkPoint>(device_corners, 2), SkSpan<const SkPoint>(corners, 2));
    SkRect device = SkRect::MakeLTRB(device_corners[0].fX, device_corners[0].fY, device_corners[1].fX,
                                     device_corners[1].fY);
    device.sort();
    if (SkPathPriv::TooBigForMath(device)) return SkIRect::MakeEmpty();
    if (!SkRectPriv::FitsInFixed(device)) return std::nullopt;
    // SkScan::FillRect: an empty rectangle draws nothing; else its rounding.
    if (device.isEmpty()) return SkIRect::MakeEmpty();
    const SkIRect pixels = device.round();
    return pixels;
}

void fill_rect_opaque(const KernelTarget& target, const SkIRect& device, const SkColor color) {
    if (!target.valid() || SkColorGetA(color) != 0xFFU || gSkForceRasterPipelineBlitter) return;
    SkIRect filled = device;
    if (!filled.intersect(target.bounds())) return;
    // SkBlitter::Choose takes the legacy blitter for an opaque colour on an
    // sRGB N32 target without dither or shader (SkBlitter::UseLegacyBlitter),
    // which keeps the colour premultiplied as SkPreMultiplyColor makes it, with
    // no colour-space step; its blitRect stores it with rect_memset32
    // (SkBlitter_ARGB32.cpp, SkARGB32_Blitter::blitRect).
    const SkPMColor value = SkPreMultiplyColor(color);
    const SkPixmap& pixmap = target.pixmap();
    SkOpts::rect_memset32(pixmap.writable_addr32(filled.left(), filled.top()), value, filled.width(),
                          pixmap.rowBytes(), filled.height());
}

// ---------------------------------------------------------------------------
// Blurred shapes.

// One prepared blurred draw: the paint, the route, the geometry and map it
// was prepared for, and the nine-patch with the blitter bounds and centre
// fill the draw core gives it. Made anew by each prepare (a nine-patch cannot
// move or be reassigned).
struct PreparedBlur::State {
    State() = default;
    // The rounded-rectangle nine-patch, made in place.
    State(const SkMaskFilterBase& filter, const SkRRect& device, const SkMatrix& matrix)
        : nine(NinePatchAccess::rrect_to_nine(filter, device, matrix)) {}
    ~State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&&) = delete;
    State& operator=(State&&) = delete;

    SkPaint paint{};
    BlurRoute route{BlurRoute::none};
    bool for_path{};
    DeviceMap map{};
    SkRRect rrect{};
    SkPath path{};
    // blur_rrect of a rectangle draws as a path (Draw::drawRect with a mask
    // filter), whose nine-patch comes from filterRects.
    bool rect_shape{};
    bool fill_center{true};
    SkRect blitter_bounds{};
    std::optional<NinePatchAccess::NinePatch> nine{};
};

namespace {

bool same_map(const DeviceMap& left, const DeviceMap& right) noexcept {
    const bool same = left.scale_x == right.scale_x && left.scale_y == right.scale_y &&
                      left.translate_x == right.translate_x && left.translate_y == right.translate_y;
    return same;
}

// The blur's paint, as the adapter's draw_box_shadow makes it; false when
// stx_skia refuses the blur.
bool blur_paint(const SkColor color, const float sigma, SkPaint& paint) {
    SkBlurMaskFilterResult blur = SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, sigma, false);
    if (!blur.filter) return false;
    paint = solid_paint(color, true);
    paint.setMaskFilter(std::move(blur.filter));
    return true;
}

// The device-space path skcpu::Draw::drawPath makes of a filled `path`
// under `matrix` (a transformed SkPathData unless the matrix is the
// identity). `storage` keeps the transformed data alive while the raw view
// is read.
std::optional<SkPathRaw> device_raw(const SkPath& path, const SkMatrix& matrix, sk_sp<SkPathData>& storage) {
    if (matrix.isIdentity()) {
        const std::optional<SkPathRaw> raw = SkPathPriv::Raw(path, SkResolveConvexity::kYes);
        return raw;
    }
    const std::optional<SkPathRaw> source = SkPathPriv::Raw(path, SkResolveConvexity::kNo);
    if (!source.has_value()) return std::nullopt;
    storage = SkPathData::MakeTransform(*source, matrix);
    if (!storage) return std::nullopt;
    const SkPathRaw raw = (*storage).raw(path.getFillType(), SkResolveConvexity::kYes);
    return raw;
}

// SkMaskFilterBase::filterPath's count of nested rectangles (countNestedRects).
std::size_t nested_rects(const SkPathRaw& raw, SkRect rects[2]) {
    if (SkPathPriv::IsNestedFillRects(raw, rects)) return 2U;
    const std::optional<SkRect> rect = raw.isRect();
    if (rect.has_value()) {
        rects[0] = *rect;
        return 1U;
    }
    return 0U;
}

// The rectangle nine-patch for `rects` (filterRects), into state.nine.
void prepare_rect_nine(PreparedBlur::State& state, const SkMatrix& matrix, const SkRect rects[2],
                       const std::size_t count, const SkRect& blitter_bounds) {
    const SkMaskFilterBase& filter = *as_MFB(state.paint.getMaskFilter());
    const SkSpan<const SkRect> span(rects, count);
    const NinePatchAccess::FilterReturn result = NinePatchAccess::rects_to_nine(filter, span, matrix, &state.nine);
    if (result == NinePatchAccess::FilterReturn::kTrue && state.nine.has_value()) {
        state.route = BlurRoute::nine_patch;
        state.fill_center = count == 1U;
        state.blitter_bounds = blitter_bounds;
        return;
    }
    state.nine.reset();
    state.route = BlurRoute::full_mask;
}

}  // namespace

PreparedBlur::PreparedBlur() = default;
PreparedBlur::~PreparedBlur() = default;
PreparedBlur::PreparedBlur(PreparedBlur&& other) noexcept = default;
PreparedBlur& PreparedBlur::operator=(PreparedBlur&& other) noexcept = default;

bool PreparedBlur::prepare_rrect(const DeviceMap& map, const SkRRect& rrect, const SkColor color,
                                 const float sigma) {
    SkPaint paint;
    if (!blur_paint(color, sigma, paint)) {
        state_.reset();
        return false;
    }
    const SkMatrix matrix = map_matrix(map);
    // The route SkCanvas::drawRRect and the draw core take: a rectangle as
    // drawRect (a path with a mask filter: filterRects' nine-patch), an oval
    // as drawOval (a full mask), else Draw::drawRRectNinePatch's nine-patch of
    // the device rounded rectangle, or a full mask where it has none.
    std::optional<SkRRect> device{};
    if (!rrect.isRect() && !rrect.isOval()) device = rrect.transform(matrix);
    std::unique_ptr<State> state{};
    if (device.has_value()) {
        state = std::make_unique<State>(*as_MFB(paint.getMaskFilter()), *device, matrix);
        if ((*state).nine.has_value()) {
            (*state).route = BlurRoute::nine_patch;
            (*state).fill_center = true;
            (*state).blitter_bounds = rrect.getBounds();
        } else {
            (*state).route = BlurRoute::full_mask;
        }
    } else {
        state = std::make_unique<State>();
        (*state).route = BlurRoute::full_mask;
    }
    (*state).paint = std::move(paint);
    (*state).for_path = false;
    (*state).map = map;
    (*state).rrect = rrect;
    if (rrect.isRect()) {
        (*state).rect_shape = true;
        const SkPath path = SkPath::Rect(rrect.getBounds().makeSorted());
        sk_sp<SkPathData> storage{};
        const std::optional<SkPathRaw> raw = device_raw(path, matrix, storage);
        SkRect rects[2] = {};
        const std::size_t count = raw.has_value() ? nested_rects(*raw, rects) : 0U;
        if (count > 0U) prepare_rect_nine(*state, matrix, rects, count, (*raw).bounds());
    }
    state_ = std::move(state);
    return true;
}

bool PreparedBlur::prepare_path(const DeviceMap& map, const SkPath& path, const SkColor color, const float sigma) {
    SkPaint paint;
    if (!blur_paint(color, sigma, paint)) {
        state_.reset();
        return false;
    }
    std::unique_ptr<State> state = std::make_unique<State>();
    (*state).paint = std::move(paint);
    (*state).route = BlurRoute::full_mask;
    (*state).for_path = true;
    (*state).map = map;
    (*state).path = path;
    const SkMatrix matrix = map_matrix(map);
    sk_sp<SkPathData> storage{};
    const std::optional<SkPathRaw> raw = device_raw(path, matrix, storage);
    SkRect rects[2] = {};
    const std::size_t count = raw.has_value() ? nested_rects(*raw, rects) : 0U;
    if (count > 0U) prepare_rect_nine(*state, matrix, rects, count, (*raw).bounds());
    state_ = std::move(state);
    return true;
}

BlurRoute PreparedBlur::route() const noexcept {
    if (!state_) return BlurRoute::none;
    return (*state_).route;
}

bool PreparedBlur::prepared_for_rrect(const DeviceMap& map, const SkRRect& rrect) const noexcept {
    if (!state_ || (*state_).route == BlurRoute::none) return true;
    const bool found = !(*state_).for_path && same_map((*state_).map, map) && (*state_).rrect == rrect;
    return found;
}

bool PreparedBlur::prepared_for_path(const DeviceMap& map, const SkPath& path) const noexcept {
    if (!state_ || (*state_).route == BlurRoute::none) return true;
    const bool found = (*state_).for_path && same_map((*state_).map, map) && (*state_).path == path;
    return found;
}

const PreparedBlur::State* PreparedBlur::state() const noexcept {
    return state_.get();
}

namespace {

// The nine-patch draw the draw core ends in (filterRects or filterRRect
// after drawDevPath or drawRRectNinePatch chose the blitter).
void draw_prepared_nine(const KernelTarget& target, const SkMatrix& matrix, const SkRasterClip& clip,
                        const PreparedBlur::State& state) {
    if (clip.isEmpty()) return;
    const skcpu::Draw draw = make_draw(target, matrix, clip);
    const SkAutoBlitterChoose blitter(draw, nullptr, state.paint, state.blitter_bounds);
    const NinePatchAccess::NinePatch& nine = *state.nine;
    SkMaskFilterDrawNine(nine.fMask, nine.fOuterRect, nine.fCenter, state.fill_center, clip, blitter.get());
}

}  // namespace

KernelStatus blur_rrect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip,
                        const SkRRect& rrect, const PreparedBlur& blur) {
    const PreparedBlur::State* const state = blur.state();
    if (!target.valid() || state == nullptr || (*state).route == BlurRoute::none) return KernelStatus::drawn;
    if ((*state).for_path || !same_map((*state).map, map) || !((*state).rrect == rrect)) {
        return KernelStatus::unprepared;
    }
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    const SkPaint& paint = (*state).paint;
    // SkCanvas::onDrawRRect: the rectangle and oval delegations quick-reject
    // the sorted bounds, the rest the bounds (already sorted).
    const SkRect bounds = rrect.getBounds().makeSorted();
    const SkM44 m44 = m44_of(map);
    if (quick_rejected(m44, raster_clip, bounds, paint)) return KernelStatus::drawn;
    const SkMatrix matrix = m44.asM33();
    if ((*state).route == BlurRoute::nine_patch) {
        // A rectangle's draw goes through drawDevPath, which drops a path too
        // large for the math before choosing its blitter.
        if ((*state).rect_shape && SkPathPriv::TooBigForMath((*state).blitter_bounds)) return KernelStatus::drawn;
        draw_prepared_nine(target, matrix, raster_clip, *state);
        return KernelStatus::drawn;
    }
    // The full mask: the draw core's own call, which consults no cache on
    // this route (prepare found the nine-patch refused before its cache
    // lookup).
    const skcpu::Draw draw = make_draw(target, matrix, raster_clip);
    if (rrect.isRect()) {
        draw.drawRect(bounds, paint);
    } else if (rrect.isOval()) {
        draw.drawOval(bounds, paint);
    } else {
        draw.drawRRect(rrect, paint);
    }
    return KernelStatus::drawn;
}

KernelStatus blur_path(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip,
                       const SkPath& path, const PreparedBlur& blur) {
    const PreparedBlur::State* const state = blur.state();
    if (!target.valid() || state == nullptr || (*state).route == BlurRoute::none) return KernelStatus::drawn;
    if (!(*state).for_path || !same_map((*state).map, map) || !((*state).path == path)) {
        return KernelStatus::unprepared;
    }
    if (!path.isFinite()) return KernelStatus::drawn;
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    const SkPaint& paint = (*state).paint;
    const SkM44 m44 = m44_of(map);
    const bool inverse = path.isInverseFillType();
    if (!inverse && quick_rejected(m44, raster_clip, path.getBounds(), paint)) return KernelStatus::drawn;
    const SkMatrix matrix = m44.asM33();
    if ((*state).route == BlurRoute::nine_patch) {
        // skcpu::Draw::drawPath then drawDevPath, then filterPath's
        // rectangles.
        if (SkPathPriv::TooBigForMath((*state).blitter_bounds)) return KernelStatus::drawn;
        draw_prepared_nine(target, matrix, raster_clip, *state);
        return KernelStatus::drawn;
    }
    canvas_draw_path(target, map, raster_clip, path, paint);
    return KernelStatus::drawn;
}

void mask_blit(const KernelTarget& target, const KernelClip& clip, const SkPixmap& mask, const SkIPoint origin,
               const SkColor color) {
    if (!target.valid() || mask.colorType() != kAlpha_8_SkColorType || mask.width() <= 0 || mask.height() <= 0 ||
        mask.addr() == nullptr) {
        return;
    }
    const SkPaint paint = solid_paint(color, true);
    if (paint.nothingToDraw()) return;
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    if (raster_clip.isEmpty()) return;
    const SkIRect placed = SkIRect::MakeXYWH(origin.x(), origin.y(), mask.width(), mask.height());
    const SkRect rect = SkRect::Make(placed);
    // SkCanvas::drawRect's quick reject (the shader mask filter's fast
    // bounds are the rectangle's whole pixels, the rectangle itself).
    SkRect reject_bounds = SkRect::Make(raster_clip.getBounds());
    reject_bounds.outset(1.0F, 1.0F);
    if (!rect.intersects(reject_bounds)) return;
    // skcpu::Draw::drawRect (a mask filter: as a path) then drawDevPath under
    // the identity: dropped when too large, the blitter chosen for the path's
    // bounds, then filterPath: the shader mask filter's mask (the image's
    // coverage inside the rectangle, zero in DrawToMask's ring around it)
    // within the clip's bounds, blitted rectangle by rectangle of the clip.
    if (SkPathPriv::TooBigForMath(rect)) return;
    SkIRect masked = placed;
    if (!masked.intersect(raster_clip.getBounds())) return;
    const SkMatrix identity = SkMatrix::I();
    const skcpu::Draw draw = make_draw(target, identity, raster_clip);
    SkAutoBlitterChoose chooser(draw, nullptr, paint, rect);
    const SkMask coverage(mask.addr8(0, 0), placed, static_cast<uint32_t>(mask.rowBytes()), SkMask::kA8_Format);
    SkAAClipBlitterWrapper wrapper(raster_clip, chooser.get());
    SkBlitter* const blitter = wrapper.getBlitter();
    SkRegion::Cliperator clipper(wrapper.getRgn(), masked);
    while (!clipper.done()) {
        (*blitter).blitMask(coverage, clipper.rect());
        clipper.next();
    }
}

// ---------------------------------------------------------------------------
// Images.

// What SkCanvas::drawImageRect and SkBitmapDevice::drawImageRect decide
// before the matrix is read: the pixels and mipmaps, the cleaned paint and
// sampling, the source-to-destination matrix and destination after the
// source is limited to the image, and the route (drawBitmap, which may take
// the sprite blitter, or a shader drawn over the destination) with that
// route's shaded paint.
struct PreparedImage::State {
    SkBitmap bitmap{};
    sk_sp<SkMipmap> mips{};
    SkPaint paint{};
    SkSamplingOptions sampling{};
    SkRect canvas_dst{};
    SkRect dst{};
    SkMatrix matrix{};
    bool bitmap_route{};
    SkPaint shaded{};
};

namespace {

// SkCanvas.cpp's fillable: finite and non-empty.
bool fillable(const SkRect& r) noexcept {
    const SkScalar w = r.width();
    const SkScalar h = r.height();
    const bool fills = SkIsFinite(w, h) && w > 0 && h > 0;
    return fills;
}

// SkDraw.cpp's make_paint_with_image_and_mips: the paint with the bitmap's
// image shader (clamped, no local matrix), or the empty shader for a bitmap
// that makes no image.
SkPaint paint_with_bitmap(const SkPaint& source, const SkBitmap& bitmap, const SkSamplingOptions& sampling,
                          sk_sp<SkMipmap> mips) {
    SkPaint paint(source);
    const sk_sp<SkImage_Raster> image = SkImage_Raster::MakeFromBitmap(bitmap, SkCopyPixelsMode::kNever, std::move(mips));
    if (image == nullptr) {
        paint.setShader(SkShaders::Empty());
        return paint;
    }
    paint.setShader((*image).makeShaderForPaint(source, SkTileMode::kClamp, SkTileMode::kClamp, sampling, nullptr));
    return paint;
}

// SkDraw.cpp's clipped_out and clipHandlesSprite.
bool clipped_out(const SkMatrix& matrix, const SkRasterClip& clip, const std::int32_t width,
                 const std::int32_t height) {
    const SkRect device = matrix.mapRect(SkRect::MakeIWH(width, height));
    const bool rejected = clip.quickReject(device.roundOut());
    return rejected;
}

bool clip_handles_sprite(const SkRasterClip& clip, const std::int32_t x, const std::int32_t y, const SkPixmap& pixmap) {
    const bool handles = clip.isBW() || clip.quickContains(SkIRect::MakeXYWH(x, y, pixmap.width(), pixmap.height()));
    return handles;
}

}  // namespace

PreparedImage::PreparedImage() = default;
PreparedImage::~PreparedImage() = default;
PreparedImage::PreparedImage(PreparedImage&& other) noexcept = default;
PreparedImage& PreparedImage::operator=(PreparedImage&& other) noexcept = default;

bool PreparedImage::prepare(const SkImage& image, const SkRect& src, const SkRect& dst,
                            const SkSamplingOptions& sampling, const float alpha, const bool antialias,
                            const bool strict) {
    state_.reset();
    // SkCanvas::drawImageRect.
    if (!fillable(dst) || !fillable(src)) return false;
    std::unique_ptr<State> state = std::make_unique<State>();
    // onDrawImageRect2: clean_paint_for_drawImage (fill, no path effect) and
    // clean_sampling_for_constraint.
    (*state).paint.setAlphaf(alpha);
    (*state).paint.setAntiAlias(antialias);
    (*state).paint.setStyle(SkPaint::kFill_Style);
    SkSamplingOptions cleaned = sampling;
    if (strict) {
        if (sampling.mipmap != SkMipmapMode::kNone) cleaned = SkSamplingOptions(sampling.filter);
        else if (sampling.isAniso()) cleaned = SkSamplingOptions(SkFilterMode::kLinear);
    }
    (*state).sampling = cleaned;
    (*state).canvas_dst = dst;
    // SkBitmapDevice::drawImageRect.
    const SkImage_Base* const base = as_IB(&image);
    SkBitmap bitmap;
    if (!(*base).getROPixels(&bitmap)) return false;
    sk_sp<SkMipmap> mips = (*base).refMips();
    const SkRect bitmap_bounds = SkRect::MakeIWH(bitmap.width(), bitmap.height());
    SkRect source = src;
    SkMatrix matrix = SkMatrix::RectToRectOrIdentity(source, dst);
    SkRect destination = dst;
    if (!bitmap_bounds.contains(src)) {
        if (!source.intersect(bitmap_bounds)) return false;
        SkRect limited = SkRect::MakeEmpty();
        matrix.mapRect(&limited, source);
        if (!limited.isFinite()) return false;
        destination = limited;
    }
    const bool source_is_subset = !source.contains(bitmap_bounds);
    bool try_draw_bitmap = false;
    SkBitmap drawn = bitmap;
    if (source_is_subset && !strict && cleaned != SkSamplingOptions()) {
        try_draw_bitmap = false;
    } else if (source_is_subset) {
        const SkIRect source_pixels = source.roundOut();
        SkBitmap subset;
        if (!bitmap.extractSubset(&subset, source_pixels)) return false;
        drawn = subset;
        mips = nullptr;
        SkScalar dx = 0;
        SkScalar dy = 0;
        if (source_pixels.fLeft > 0) dx = SkIntToScalar(source_pixels.fLeft);
        if (source_pixels.fTop > 0) dy = SkIntToScalar(source_pixels.fTop);
        if (dx != 0 || dy != 0) matrix.preTranslate(dx, dy);
        const SkRect extracted = SkRect::MakeIWH(drawn.width(), drawn.height());
        try_draw_bitmap = extracted == source;
    } else {
        try_draw_bitmap = true;
    }
    // CanApplyDstMatrixAsCTM: the paint has no mask filter.
    (*state).bitmap_route = try_draw_bitmap;
    (*state).matrix = matrix;
    (*state).dst = destination;
    if (try_draw_bitmap) {
        (*state).shaded = paint_with_bitmap((*state).paint, drawn, cleaned, mips);
    } else {
        const sk_sp<SkImage_Raster> raster = SkImage_Raster::MakeFromBitmap(drawn, SkCopyPixelsMode::kNever, mips);
        if (raster == nullptr) return false;
        sk_sp<SkShader> shader =
            (*raster).makeShaderForPaint((*state).paint, SkTileMode::kClamp, SkTileMode::kClamp, cleaned, &matrix);
        if (!shader) return false;
        (*state).shaded = (*state).paint;
        (*state).shaded.setStyle(SkPaint::kFill_Style);
        (*state).shaded.setShader(std::move(shader));
    }
    (*state).bitmap = drawn;
    (*state).mips = std::move(mips);
    state_ = std::move(state);
    return true;
}

bool PreparedImage::prepared() const noexcept {
    return state_ != nullptr;
}

const PreparedImage::State* PreparedImage::state() const noexcept {
    return state_.get();
}

void image_rect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip,
                const PreparedImage& image) {
    const PreparedImage::State* const state = image.state();
    if (!target.valid() || state == nullptr) return;
    SkRasterClip storage;
    const SkRasterClip& raster_clip = resolved_clip(target, clip, storage);
    const SkM44 m44 = m44_of(map);
    // onDrawImageRect2's quick reject, on the destination the caller gave.
    if (quick_rejected(m44, raster_clip, (*state).canvas_dst, (*state).paint)) return;
    const SkMatrix matrix = m44.asM33();
    const skcpu::Draw draw = make_draw(target, matrix, raster_clip);
    if (!(*state).bitmap_route) {
        // The image shader drawn over the destination (SkBitmapDevice::drawRect).
        draw.drawRect((*state).dst, (*state).shaded);
        return;
    }
    // skcpu::Draw::drawBitmap with the prepared shaded paint.
    const SkBitmap& bitmap = (*state).bitmap;
    if (raster_clip.isEmpty() || bitmap.width() == 0 || bitmap.height() == 0 ||
        bitmap.colorType() == kUnknown_SkColorType) {
        return;
    }
    const SkMatrix total = matrix * (*state).matrix;
    if (clipped_out(total, raster_clip, bitmap.width(), bitmap.height())) return;
    const SkPaint& paint = (*state).paint;
    if (!SkColorTypeIsAlphaOnly(bitmap.colorType()) &&
        SkTreatAsSprite(total, bitmap.dimensions(), (*state).sampling, paint.isAntiAlias())) {
        const std::optional<SkPixmap> pixels = bitmap.peekPixels();
        if (!pixels) return;
        const std::int32_t x = SkScalarRoundToInt(total.getTranslateX());
        const std::int32_t y = SkScalarRoundToInt(total.getTranslateY());
        if (clip_handles_sprite(raster_clip, x, y, *pixels)) {
            SkSTArenaAlloc<kSkBlitterContextSize> allocator;
            SkBlitter* const blitter = SkBlitter::ChooseSprite(draw.fDst, paint, *pixels, x, y, &allocator,
                                                               raster_clip.clipShader());
            if (blitter != nullptr) {
                SkScan::FillIRect(SkIRect::MakeXYWH(x, y, (*pixels).width(), (*pixels).height()), raster_clip,
                                  blitter);
                return;
            }
        }
    }
    const SkRect source_bounds = SkRect::MakeIWH(bitmap.width(), bitmap.height());
    draw.drawRect(source_bounds, (*state).shaded, &(*state).matrix, &(*state).dst);
}

}  // namespace stx_skia::kernels
