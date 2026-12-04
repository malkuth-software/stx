#pragma once
// Drawing kernels: SkCanvas's draws entered below the canvas.
//
// Each kernel writes exactly the pixels the SkCanvas call it names would write
// into a raster surface of the same pixels, matrix and clip, because it runs
// the canvas's quick reject and then the same skcpu::Draw call, with the same
// blitters beneath (src/core/SkDraw.cpp), that SkBitmapDevice makes. There is
// no canvas, no save stack and no device: the caller states the target, the
// map and the clip on every call.
//
// Vocabulary:
// - KernelTarget: the pixels drawn into, premultiplied BGRA8 in sRGB (the
//   format of a raster SkSurface made with kBGRA_8888_SkColorType,
//   kPremul_SkAlphaType and SkColorSpace::MakeSRGB()). Borrowed: the caller
//   keeps the pixels alive and unmoved while a kernel runs on them.
// - DeviceMap: the canvas matrix, scale and translation only. The map_*
//   functions build it with the canvas's own arithmetic (SkM44 in this
//   library), so a caller never recomputes it.
// - KernelClip: the canvas clip. Either a device rectangle (what clip_rect
//   calls leave on a canvas with no antialiased clip and no complex region),
//   or a PreparedClip the caller built once with the clip calls the canvas
//   would have received, in their order, and keeps.
// - Prepared objects (PreparedClip, PreparedShader, PreparedStroke,
//   PreparedBlur, PreparedImage): plain handles the caller owns. Their
//   prepare functions do every construction and the only resource-cache
//   lookups; kernels read them const.
//
// Threads: kernels hold no global mutable state on their path apart from what
// stx_skia/docs/CONVERSION.md "Drawing kernels" lists (reference counts of the
// shared sRGB colour space and of a prepared object's shader or path, which are
// atomic). Several threads may run kernels at once on one KernelTarget when
// their clips are disjoint device rectangles. Prepare functions run on one
// thread at a time per prepared object; those that consult the process-wide
// mask cache take its mutex.
//
// Limits: a target larger than 8191 pixels on either side is refused
// (KernelTarget::valid is false): the canvas would tile it (SkBitmapDevice's
// SkDrawTiler) and the kernels do not.

#include "include/core/SkColor.h"
#include "include/core/SkImage.h"
#include "include/core/SkM44.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPath.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkPoint.h"
#include "include/core/SkRRect.h"
#include "include/core/SkRect.h"
#include "include/core/SkRegion.h"
#include "include/core/SkSamplingOptions.h"
#include "include/core/SkShader.h"
#include "include/core/SkSpan.h"
#include "include/core/SkSurfaceProps.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

class SkCanvas;

namespace stx_skia::kernels {

// The target of every kernel: `pixels` premultiplied BGRA8 sRGB, `width` x
// `height`, `row_bytes` apart. valid is false (and every kernel draws nothing)
// when a dimension is not positive, a side exceeds 8191, row_bytes is less
// than width * 4, or pixels is null.
class KernelTarget final {
public:
    KernelTarget() noexcept;
    KernelTarget(void* pixels, std::size_t row_bytes, std::int32_t width, std::int32_t height);
    ~KernelTarget();
    KernelTarget(const KernelTarget& other);
    KernelTarget& operator=(const KernelTarget& other);
    KernelTarget(KernelTarget&& other) noexcept;
    KernelTarget& operator=(KernelTarget&& other) noexcept;

    [[nodiscard]] bool valid() const noexcept;
    // The pixels with their image info; borrowed from this target.
    [[nodiscard]] const SkPixmap& pixmap() const& noexcept;
    const SkPixmap& pixmap() const&& = delete;
    // The whole target as a device rectangle.
    [[nodiscard]] SkIRect bounds() const noexcept;
    // The surface properties a raster surface made without properties has.
    [[nodiscard]] const SkSurfaceProps& props() const& noexcept;
    const SkSurfaceProps& props() const&& = delete;

private:
    SkPixmap pixmap_{};
    SkSurfaceProps props_{};
    bool valid_{};
};

// The canvas matrix when it scales and translates only:
//   device x = scale_x * x + translate_x, device y = scale_y * y + translate_y.
struct DeviceMap final {
    float scale_x{1.0F};
    float scale_y{1.0F};
    float translate_x{0.0F};
    float translate_y{0.0F};
};

// The identity.
[[nodiscard]] DeviceMap identity_map() noexcept;
// SkCanvas::scale(sx, sy) applied to `map` (SkM44::preScale).
[[nodiscard]] DeviceMap map_scaled(const DeviceMap& map, float sx, float sy) noexcept;
// SkCanvas::translate(dx, dy) applied to `map` (SkM44::preTranslate; nothing
// when both are zero, as the canvas skips it).
[[nodiscard]] DeviceMap map_translated(const DeviceMap& map, float dx, float dy) noexcept;
// SkMatrix::postTranslate(dx, dy) of `map`'s matrix, as a canvas given
// setMatrix(matrix.postTranslate(...)) holds it.
[[nodiscard]] DeviceMap map_post_translated(const DeviceMap& map, float dx, float dy) noexcept;
// SkCanvas::concat(matrix) applied to `map` (SkM44::preConcat), or nothing
// when the product is not a scale and translation.
[[nodiscard]] std::optional<DeviceMap> map_concatenated(const DeviceMap& map, const SkMatrix& matrix) noexcept;
// The canvas's SkM44 for `map`, and the SkMatrix getTotalMatrix() returns.
[[nodiscard]] SkM44 map_m44(const DeviceMap& map) noexcept;
[[nodiscard]] SkMatrix map_matrix(const DeviceMap& map) noexcept;

// A clip the canvas would hold after a sequence of clip calls, built by the
// same SkRasterClip operations (SkRasterClipStack: clipRect, clipRRect,
// clipPath, clipRegion) in the caller's order, starting from the whole
// target. Building allocates (an antialiased clip keeps its coverage runs,
// a complex region its spans); the storage is released with the object or
// replaced by the next reset. Moving keeps the storage.
class PreparedClip final {
public:
    PreparedClip();
    ~PreparedClip();
    PreparedClip(const PreparedClip&) = delete;
    PreparedClip& operator=(const PreparedClip&) = delete;
    PreparedClip(PreparedClip&& other) noexcept;
    PreparedClip& operator=(PreparedClip&& other) noexcept;

    // The whole target, as a new canvas's clip (antialiasing disabled, as the
    // canvas disables it, where the target needs tiled scan conversion).
    void reset(const KernelTarget& target);
    // The same for a target of `width` x `height` not yet allocated (its
    // clips can be prepared before its pixels exist); a dimension that is not
    // positive gives an empty clip.
    void reset(std::int32_t width, std::int32_t height);
    // A copy of `other`'s clip (sharing an antialiased clip's runs).
    void assign(const PreparedClip& other);
    // SkCanvas::clipRegion(region, kIntersect): `region` in device pixels.
    void intersect_region(const SkRegion& region);
    // SkCanvas::clipRect(rect, kIntersect, antialias) under `map`.
    void intersect_rect(const DeviceMap& map, const SkRect& rect, bool antialias);
    // SkCanvas::clipRRect(rrect, kIntersect, antialias) under `map`.
    void intersect_rrect(const DeviceMap& map, const SkRRect& rrect, bool antialias);
    // SkCanvas::clipPath(path, kIntersect, antialias) under `map`.
    void intersect_path(const DeviceMap& map, const SkPath& path, bool antialias);
    // The device bounds of the clip (empty when it clips everything).
    [[nodiscard]] SkIRect bounds() const noexcept;
    [[nodiscard]] bool empty() const noexcept;
    // True while the clip is one device rectangle (no antialiasing, no
    // complex region): a KernelClip::of_rect(bounds()) is then the same clip.
    [[nodiscard]] bool is_rect() const noexcept;

    struct State;
    // The clip's state, for the kernels; null before reset.
    [[nodiscard]] const State* state() const noexcept;

private:
    std::unique_ptr<State> state_;
};

// The clip a kernel draws under: a device rectangle (`prepared` null), or a
// prepared clip, which then holds the whole clip (`rect` is its bounds and is
// not read).
struct KernelClip final {
    SkIRect rect{};
    const PreparedClip* prepared{};

    [[nodiscard]] static KernelClip of_rect(const SkIRect& device) noexcept;
    [[nodiscard]] static KernelClip of_prepared(const PreparedClip& clip) noexcept;
};

// SkRasterClip's rounding of a non-antialiased clip rectangle under `map`:
// the device pixels whose centres the mapped rectangle contains. A rectangle
// that is not finite clips nothing (the canvas ignores it): the largest
// rectangle.
[[nodiscard]] SkIRect device_clip_rect(const DeviceMap& map, const SkRect& rect) noexcept;

// Edges of a filled shape: antialiased (the paint's antialias flag on) or
// hard (off: the pixels whose centres the shape contains).
enum class Edges : std::uint8_t { antialiased, hard };

// ---------------------------------------------------------------------------
// Solid colours. `color` is unpremultiplied ARGB (SkColor); the paint is
// source-over with no shader, filter or effect.

// SkCanvas::drawRect(rect, paint) with a fill paint.
void fill_rect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRect& rect,
               SkColor color, Edges edges);
// SkCanvas::drawRRect(rrect, paint), fill, antialiased.
void fill_rrect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRRect& rrect,
                SkColor color);
// SkCanvas::drawDRRect(outer, inner, paint), fill, antialiased.
void fill_drrect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRRect& outer,
                 const SkRRect& inner, SkColor color);
// SkCanvas::drawRect(rect, paint) with an antialiased stroke paint of
// `width` (default joins, caps and miter).
void stroke_rect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRect& rect,
                 SkColor color, float width);
// SkCanvas::drawRRect(rrect, paint) with an antialiased stroke paint of
// `width`.
void stroke_rrect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRRect& rrect,
                  SkColor color, float width);
// SkCanvas::drawLine(from, to, paint) with an antialiased stroke paint of
// `width`.
void draw_line(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, SkPoint from, SkPoint to,
               SkColor color, float width);
// SkCanvas::drawPath(path, paint) with a fill paint. The path is the caller's,
// built once and kept (its fill type decides the rule).
void fill_path(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkPath& path,
               SkColor color, Edges edges);
// SkCanvas::clear(transparent) under a rectangle clip: every pixel of
// `device` within the target becomes zero.
void clear_transparent(const KernelTarget& target, const SkIRect& device);

// The device pixels fill_rect(..., Edges::hard) covers for `rect` under
// `map` before any clip, as skcpu::Draw::drawRect maps it and SkScan::FillRect
// rounds it: empty where the canvas draws nothing (a rectangle that is not
// finite or too large for the draw core's arithmetic), or nothing where the
// draw core would fill it as a path instead (a corner outside SkFixed range),
// and the caller must use fill_rect.
[[nodiscard]] std::optional<SkIRect> hard_fill_pixels(const DeviceMap& map, const SkRect& rect) noexcept;

// fill_rect(..., Edges::hard) of an opaque colour (alpha 255) where the clip
// is a device rectangle: `device` is hard_fill_pixels intersected with that
// rectangle (and the target). Every pixel of it is stored as the colour's
// premultiplied value through SkOpts::rect_memset32, the row store the
// legacy opaque blitter (SkARGB32_Blitter::blitRect) ends in: no paint, no
// blitter, no arena. A colour that is not opaque draws nothing, as does a
// process that forced the raster-pipeline blitter (stx_skia's own tests).
void fill_rect_opaque(const KernelTarget& target, const SkIRect& device, SkColor color);

// ---------------------------------------------------------------------------
// Strokes with joins, caps and dashes.

// An antialiased stroke paint: colour, width, join, cap, miter limit and an
// optional dash, built once (the dash path effect is made here).
class PreparedStroke final {
public:
    PreparedStroke();
    ~PreparedStroke();
    PreparedStroke(const PreparedStroke&) = delete;
    PreparedStroke& operator=(const PreparedStroke&) = delete;
    PreparedStroke(PreparedStroke&& other) noexcept;
    PreparedStroke& operator=(PreparedStroke&& other) noexcept;

    // False, leaving the stroke unprepared (draws nothing), when stx_skia
    // refuses the dash (SkDashPathEffect::Make); an empty `dashes` is solid.
    bool prepare(SkColor color, float width, SkPaint::Join join, SkPaint::Cap cap, float miter_limit,
                 SkSpan<const float> dashes, float dash_phase);
    [[nodiscard]] bool prepared() const noexcept;
    [[nodiscard]] const SkPaint& paint() const& noexcept;
    const SkPaint& paint() const&& = delete;

private:
    SkPaint paint_{};
    bool prepared_{};
};

// SkCanvas::drawPath(path, stroke.paint()).
void stroke_path(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkPath& path,
                 const PreparedStroke& stroke);

// ---------------------------------------------------------------------------
// Shaders (gradients): a shader made once, held with its paints.

class PreparedShader final {
public:
    PreparedShader();
    ~PreparedShader();
    PreparedShader(const PreparedShader&) = delete;
    PreparedShader& operator=(const PreparedShader&) = delete;
    PreparedShader(PreparedShader&& other) noexcept;
    PreparedShader& operator=(PreparedShader&& other) noexcept;

    // Holds `shader` in an opaque-colour paint per edge kind; null unprepares.
    void prepare(sk_sp<SkShader> shader);
    [[nodiscard]] bool prepared() const noexcept;
    [[nodiscard]] const SkPaint& paint(Edges edges) const& noexcept;
    const SkPaint& paint(Edges edges) const&& = delete;

private:
    SkPaint antialiased_{};
    SkPaint hard_{};
    bool prepared_{};
};

// SkCanvas::drawRect(rect, paint) with the shader's paint.
void fill_rect_shaded(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip, const SkRect& rect,
                      const PreparedShader& shader, Edges edges);

// ---------------------------------------------------------------------------
// Blurred shapes (box shadows): SkMaskFilter::MakeBlur(kNormal, sigma,
// respectCTM false) on an antialiased paint of one colour.

// How a blurred draw reaches the pixels, decided by prepare as the draw core
// decides it: a nine-patch from the mask cache (a rectangle, a pair of nested
// rectangles, or a rounded rectangle with a stretchable middle), or a full
// mask blurred on every draw (ovals, rounded rectangles too small to stretch,
// rounded holes; this route allocates its mask while drawing).
enum class BlurRoute : std::uint8_t { none, nine_patch, full_mask };

class PreparedBlur final {
public:
    PreparedBlur();
    ~PreparedBlur();
    PreparedBlur(const PreparedBlur&) = delete;
    PreparedBlur& operator=(const PreparedBlur&) = delete;
    PreparedBlur(PreparedBlur&& other) noexcept;
    PreparedBlur& operator=(PreparedBlur&& other) noexcept;

    // For blur_rrect(rrect) under `map`: the paint, and the route
    // with its nine-patch taken from (or added to) the process-wide mask
    // cache. False (route none, draws nothing) when the blur is refused.
    bool prepare_rrect(const DeviceMap& map, const SkRRect& rrect, SkColor color, float sigma);
    // For blur_path(path) under `map`.
    bool prepare_path(const DeviceMap& map, const SkPath& path, SkColor color, float sigma);
    [[nodiscard]] BlurRoute route() const noexcept;
    // Whether blur_rrect(map, rrect) or blur_path(map, path) would find this
    // preparation (route none counts as found: it draws nothing either way).
    [[nodiscard]] bool prepared_for_rrect(const DeviceMap& map, const SkRRect& rrect) const noexcept;
    [[nodiscard]] bool prepared_for_path(const DeviceMap& map, const SkPath& path) const noexcept;

    struct State;
    [[nodiscard]] const State* state() const noexcept;

private:
    std::unique_ptr<State> state_;
};

// Whether a prepared draw found its preparation: `unprepared` when the
// prepared object was made for other geometry or another map (nothing drawn).
enum class KernelStatus : std::uint8_t { drawn, unprepared };

// SkCanvas::drawRRect(rrect, paint) with the blur's paint, which prepare_rrect
// prepared for this `map` and `rrect`.
KernelStatus blur_rrect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip,
                        const SkRRect& rrect, const PreparedBlur& blur);
// SkCanvas::drawPath(path, paint) with the blur's paint, which prepare_path
// prepared for this `map` and `path`.
KernelStatus blur_path(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip,
                       const SkPath& path, const PreparedBlur& blur);

// An A8 coverage mask blitted in one colour at a whole-pixel device origin:
// the pixels of SkCanvas::drawRect(mask's device rectangle, paint) under the
// identity matrix, where paint is `color`, antialiased, with
// SkShaderMaskFilter::Make(mask image's shader, nearest, placed at the
// origin). `mask` is borrowed for the call.
void mask_blit(const KernelTarget& target, const KernelClip& clip, const SkPixmap& mask, SkIPoint origin,
               SkColor color);

// ---------------------------------------------------------------------------
// Images: SkCanvas::drawImageRect(image, src, dst, sampling, &paint,
// constraint) with a paint of alpha `alpha` and antialias `antialias`.

class PreparedImage final {
public:
    PreparedImage();
    ~PreparedImage();
    PreparedImage(const PreparedImage&) = delete;
    PreparedImage& operator=(const PreparedImage&) = delete;
    PreparedImage(PreparedImage&& other) noexcept;
    PreparedImage& operator=(PreparedImage&& other) noexcept;

    // Everything of the draw that does not depend on the map: the image's
    // pixels (shared with it), the source-to-destination matrix, the route
    // and the image shader. False (draws nothing) where the canvas would draw
    // nothing for any map (an unreadable image, an empty source).
    bool prepare(const SkImage& image, const SkRect& src, const SkRect& dst, const SkSamplingOptions& sampling,
                 float alpha, bool antialias, bool strict);
    [[nodiscard]] bool prepared() const noexcept;

    struct State;
    [[nodiscard]] const State* state() const noexcept;

private:
    std::unique_ptr<State> state_;
};

void image_rect(const KernelTarget& target, const DeviceMap& map, const KernelClip& clip,
                const PreparedImage& image);

}  // namespace stx_skia::kernels
