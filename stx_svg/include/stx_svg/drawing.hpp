#pragma once

// stx_svg::Drawing: what the SVG reader (reader.hpp) produces. A drawing is
// flat and immutable: a handful of tables in one block of bytes, every
// reference between them an index, laid out as GUI.Forms' paint list wants
// its payloads (verbs with the paint list's PaintPathVerb values, a paint
// map's six numbers in its order, gradient ramps in the gradient kernel's
// sample layout), so a consumer copies or points instead of converting.
//
// What a drawing holds:
// - draws, in paint order: a filled or stroked path, or a group bracket
//   (begin_group ... end_group) carrying an opacity and a clip;
// - paths: verbs and points in the coordinates of the element that drew
//   them; a draw's map takes them to the drawing's user space (the root
//   viewBox's coordinates). A path drawn by several `use` instances is
//   stored once;
// - paints: a solid colour, a gradient with its map, or a slot;
// - slots: colours the file leaves open, for the consumer to fill at draw
//   time: `currentColor` and each CSS variable a paint names
//   (`var(--accent, #3366cc)` is the slot "accent" with that fallback). This
//   is what makes one read of an icon themeable;
// - gradients, their stops, and (when no stop is a slot) the ramp already
//   sampled, ready for the gradient kernel;
// - clips: unions of paths, each with its map and fill rule, optionally
//   inside a further clip;
// - labels: the id and classes of the element a draw came from;
// - the frame: viewBox, preserveAspectRatio, intrinsic size;
// - diagnostics: what was skipped, by kind and count. Skipping is never a
//   failure (DESIGN.md, "Recorded and skipped").
//
// The style cascade, inheritance, units, `use`, `defs`, `switch` and
// transforms are resolved by the reader; a consumer sees none of them.
//
// A block is opened with Drawing::open, which validates every table and
// every index before any accessor is used (a drawing may come from a pack
// built elsewhere), so a consumer indexes without checks of its own. The
// block is borrowed for the drawing's life.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace stx_svg {

// The index a reference holds when it refers to nothing.
inline constexpr std::uint32_t no_index = 0xFFFFFFFFU;

// Blocks a drawing or a pack lives in are aligned to this many bytes.
inline constexpr std::size_t block_alignment = 8U;

// The verbs, with GUI.Forms' PaintPathVerb values and stxlib::path_data's
// (arcs are lowered to cubics, so 4, PaintPathVerb's arc_to, never occurs).
enum class Verb : std::uint8_t {
    move = 0,
    line = 1,
    quadratic = 2,
    cubic = 3,
    close = 5,
};

struct Point final {
    float x{0.0F};
    float y{0.0F};
};

// An affine map, in GUI.Forms' PaintMap order: x' = a x + c y + e,
// y' = b x + d y + f.
struct Map final {
    float a{1.0F};
    float b{0.0F};
    float c{0.0F};
    float d{1.0F};
    float e{0.0F};
    float f{0.0F};
};

// An axis-aligned box; empty when left > right.
struct Box final {
    float left{1.0F};
    float top{1.0F};
    float right{0.0F};
    float bottom{0.0F};
};

// A straight (not premultiplied) sRGB colour.
struct Colour final {
    std::uint8_t red{0U};
    std::uint8_t green{0U};
    std::uint8_t blue{0U};
    std::uint8_t alpha{255U};
};

// A run of verbs and points; `box` bounds its points in its own
// coordinates (control points included).
struct Path final {
    std::uint32_t first_verb{0U};
    std::uint32_t verb_count{0U};
    std::uint32_t first_point{0U};
    std::uint32_t point_count{0U};
    Box box{};
};

enum class FillRule : std::uint8_t {
    nonzero = 0,
    even_odd = 1,
};

enum class PaintKind : std::uint8_t {
    solid = 0,
    slot = 1,
    gradient = 2,
};

// What fills or strokes a draw. solid: `colour`. slot: `slot`, filled by the
// consumer (Slot::fallback when it has none). gradient: `gradient`, whose
// coordinates `map` takes to the draw's path coordinates (the bounding box
// for objectBoundingBox units and gradientTransform folded in).
// These records are copied into the pack byte for byte. Spell out the
// alignment gaps so they have deterministic values on every compiler.
struct Paint final {
    PaintKind kind{PaintKind::solid};
    Colour colour{};
    std::array<std::uint8_t, 3> reserved{};
    std::uint32_t slot{no_index};
    std::uint32_t gradient{no_index};
    Map map{};
};

enum class LineCap : std::uint8_t {
    butt = 0,
    round = 1,
    square = 2,
};

enum class LineJoin : std::uint8_t {
    miter = 0,
    round = 1,
    bevel = 2,
};

inline constexpr std::size_t maximum_dashes = 8U;

// A stroke's style, its lengths in the draw's path coordinates (or in
// device pixels when non_scaling).
struct Stroke final {
    float width{1.0F};
    float miter_limit{4.0F};
    LineCap cap{LineCap::butt};
    LineJoin join{LineJoin::miter};
    // vector-effect: non-scaling-stroke (0 or 1).
    std::uint8_t non_scaling{0U};
    // Dash lengths, an even count (an odd list is repeated, as SVG says);
    // 0 for a solid stroke.
    std::uint8_t dash_count{0U};
    float dash_offset{0.0F};
    std::array<float, maximum_dashes> dashes{};
};

enum class DrawKind : std::uint8_t {
    fill = 0,
    stroke = 1,
    begin_group = 2,
    end_group = 3,
    // Only in the mask draws table: the brackets around a mask's content.
    begin_mask = 4,
    end_mask = 5,
};

// One step of the drawing. fill and stroke: `path` through `map`, painted
// with `paint` at `opacity` (fill-opacity or stroke-opacity, times the
// element's opacity where no group was needed for it), inside `clip`;
// `stroke` for a stroke. begin_group: what follows up to its end_group is
// drawn to a layer, composited at `opacity` inside `clip`. `box` bounds
// what the draw covers in user space (strokes widened); a group's box is
// its clip's, or empty when it has none. `label` names the element it came
// from. `mask`: a begin_group's mask (Mask), applied to the group's layer
// before it is composited, or the mask a begin_mask opens; no_index
// otherwise.
struct Draw final {
    DrawKind kind{DrawKind::fill};
    FillRule rule{FillRule::nonzero};
    std::array<std::uint8_t, 2> reserved{};
    std::uint32_t path{no_index};
    std::uint32_t paint{no_index};
    std::uint32_t stroke{no_index};
    std::uint32_t map{no_index};
    std::uint32_t clip{no_index};
    std::uint32_t label{no_index};
    std::uint32_t mask{no_index};
    float opacity{1.0F};
    Box box{};
};

// How a mask's content becomes its weight: SVG's luminance (mask-type
// luminance, the default: 0.2126 R + 0.7152 G + 0.0722 B of the
// premultiplied content, so luminance times alpha, on the sRGB-encoded
// values) or its alpha (mask-type alpha).
enum class MaskMode : std::uint8_t {
    luminance = 0,
    alpha = 1,
};

// A mask (SVG 1.1 section 14.4): its content is the run of `draw_count`
// draws of the mask draws table from `first_draw` (between its begin_mask
// and end_mask, with the content's own masks' runs nested inside, which a
// player skips by their records). The content is drawn to a layer of its
// own, in the drawing's user space through each draw's map, and read by
// `mode`; outside the mask region the weight is 0. The region, when
// `has_region` is 1, is `region` through the map `region_map`; without
// one (a group's mask in bounding-box units, whose box the reader does not
// know) the content alone bounds it.
// How deeply masks' content may nest (a masked element inside a mask's
// content, and so on).
inline constexpr std::size_t maximum_mask_nesting = 32U;

struct Mask final {
    std::uint32_t first_draw{0U};
    std::uint32_t draw_count{0U};
    std::uint32_t region_map{no_index};
    std::uint8_t has_region{0U};
    MaskMode mode{MaskMode::luminance};
    std::array<std::uint8_t, 2> reserved{};
    Box region{};
};

enum class GradientKind : std::uint8_t {
    linear = 0,
    radial = 1,
};

enum class Spread : std::uint8_t {
    pad = 0,
    reflect = 1,
    repeat = 2,
};

// color-interpolation on the gradient: SVG's default sRGB, or linearRGB.
enum class Interpolation : std::uint8_t {
    srgb = 0,
    linear_rgb = 1,
};

// The stx_skia gradient kernel's ramp: ramp_steps + 1 samples a span.
inline constexpr std::uint32_t ramp_steps = 64U;
inline constexpr std::uint32_t maximum_stops = 64U;

// A gradient in its own coordinates (Paint::map takes them to a path's).
// linear: from (x1, y1) to (x2, y2). radial: centre (cx, cy) radius r,
// focus (fx, fy) radius fr. Its stops are sorted, offsets within [0, 1].
// When no stop is a slot, `samples` is its ramp: ramp_steps + 1 samples a
// span between neighbouring stops (one for a single stop), each a
// premultiplied BGRA8 word (alpha << 24 | red << 16 | green << 8 | blue),
// interpolated in `interpolation` space; the ramp's offsets are the stops'.
// With a slot among its stops `sample_count` is 0 and the consumer samples
// after filling the slots.
struct Gradient final {
    GradientKind kind{GradientKind::linear};
    Spread spread{Spread::pad};
    Interpolation interpolation{Interpolation::srgb};
    std::uint8_t reserved{};
    float x1{0.0F};
    float y1{0.0F};
    float x2{1.0F};
    float y2{0.0F};
    float cx{0.5F};
    float cy{0.5F};
    float r{0.5F};
    float fx{0.5F};
    float fy{0.5F};
    float fr{0.0F};
    std::uint32_t first_stop{0U};
    std::uint32_t stop_count{0U};
    std::uint32_t first_sample{0U};
    std::uint32_t sample_count{0U};
};

// A gradient stop. `colour` is its colour with stop-opacity folded into its
// alpha; for a slot stop, `slot` names it and `opacity` is the stop-opacity
// the slot's colour is drawn at.
struct Stop final {
    float offset{0.0F};
    Colour colour{};
    std::uint32_t slot{no_index};
    float opacity{1.0F};
};

// A clip: the union of `shape_count` shapes from `first_shape`, inside
// `parent` (another clip) when that is not no_index. No shapes clip
// everything away.
struct Clip final {
    std::uint32_t first_shape{0U};
    std::uint32_t shape_count{0U};
    std::uint32_t parent{no_index};
    Box box{};
};

// One shape of a clip: `path` through `map` (to user space), by `rule`.
struct ClipShape final {
    std::uint32_t path{no_index};
    std::uint32_t map{no_index};
    FillRule rule{FillRule::nonzero};
    std::array<std::uint8_t, 3> reserved{};
};

// A colour the file leaves open. `name` is "currentColor" or a CSS
// variable's name without its dashes ("accent"); the fallback is what the
// file gives (the computed `color` for currentColor, a var()'s second
// argument, transparent black when it gives none).
struct Slot final {
    std::uint32_t name_offset{0U};
    std::uint32_t name_bytes{0U};
    Colour fallback{};
    // 1 for currentColor, 0 for a variable.
    std::uint8_t current_colour{0U};
    std::array<std::uint8_t, 3> reserved{};
};

// The id and class attributes of an element some draw came from, as runs of
// the names table (empty runs for attributes it lacks).
struct Label final {
    std::uint32_t id_offset{0U};
    std::uint32_t id_bytes{0U};
    std::uint32_t class_offset{0U};
    std::uint32_t class_bytes{0U};
};

enum class Align : std::uint8_t {
    none = 0,
    x_min_y_min = 1,
    x_mid_y_min = 2,
    x_max_y_min = 3,
    x_min_y_mid = 4,
    x_mid_y_mid = 5,
    x_max_y_mid = 6,
    x_min_y_max = 7,
    x_mid_y_max = 8,
    x_max_y_max = 9,
};

// The root element's frame. Without a viewBox the user space is the
// viewport's own pixels. width and height are the intrinsic size in CSS
// pixels (the viewBox's size, or 100 x 100, where the file gives none or a
// percentage).
struct Frame final {
    // Flags are 0 or 1 (bytes, so a block from elsewhere is checked, not
    // read as a bool).
    std::uint8_t has_view_box{0U};
    std::array<std::uint8_t, 3> reserved{};
    Box view_box{};
    float width{0.0F};
    float height{0.0F};
    Align align{Align::x_mid_y_mid};
    std::uint8_t slice{0U};
    std::array<std::uint8_t, 2> tail{};
};

static_assert(sizeof(Slot) == 16 && sizeof(ClipShape) == 12 && sizeof(Frame) == 32);
static_assert(offsetof(Paint, slot) == 8 && offsetof(Draw, path) == 4 &&
              offsetof(Mask, region) == 16 && offsetof(Gradient, x1) == 4);

// What the reader skipped or changed, counted by kind.
enum class Skipped : std::uint8_t {
    // No text provider, missing glyphs or an unsupported text construct.
    text = 0,
    image = 1,
    pattern = 2,
    marker = 3,
    // A mask the drawing cannot hold, drawn unmasked: one used inside its
    // own content (a cycle), or content in bounding-box units on a group,
    // whose box the reader does not know. A filter's content is drawn
    // unfiltered (DESIGN_OUTPUT_FIRST.md, Q5).
    mask = 4,
    filter = 5,
    foreign_object = 6,
    animation = 7,
    script = 8,
    unknown_element = 9,
    // Path data drawn up to its first error (SVG 1.1 F.2).
    invalid_path = 10,
    // A value that does not parse; the property keeps its inherited or
    // initial value.
    invalid_value = 11,
    // A url() to no element or to the wrong kind: the reference is ignored.
    invalid_reference = 12,
    // A selector beyond simple type, class, id and universal ones, or a
    // rule beyond the limit.
    unsupported_selector = 13,
    // A clip the drawing cannot hold: a clipPath's clip beyond one level, a
    // clip on a clip's child, or objectBoundingBox units on a group.
    unsupported_clip = 14,
    // Stops past maximum_stops, dropped.
    stops_dropped = 15,
    // A dash list longer than maximum_dashes: drawn solid.
    dashes_dropped = 16,
    // mix-blend-mode or isolation other than normal: drawn normally.
    blend_mode = 17,
    // Lengths in units that need a font (em, ex) read with a 16px font.
    font_relative_length = 18,
};

inline constexpr std::size_t skipped_kinds = 19U;

// A stable lower-case name ("invalid_path"); "unknown" outside the set.
[[nodiscard]] std::string_view skipped_name(Skipped kind) noexcept;

struct Diagnostics final {
    std::array<std::uint32_t, skipped_kinds> counts{};

    [[nodiscard]] std::uint32_t count(const Skipped kind) const noexcept {
        const std::size_t index = static_cast<std::size_t>(kind);
        const std::uint32_t value = index < counts.size() ? counts[index] : 0U;
        return value;
    }
    [[nodiscard]] bool clean() const noexcept {
        for (const std::uint32_t value : counts) {
            if (value != 0U) return false;
        }
        return true;
    }
};

// The tables of a drawing, in block order.
enum class Table : std::uint8_t {
    verbs = 0,
    points = 1,
    paths = 2,
    maps = 3,
    paints = 4,
    strokes = 5,
    draws = 6,
    gradients = 7,
    stops = 8,
    samples = 9,
    clips = 10,
    clip_shapes = 11,
    slots = 12,
    labels = 13,
    names = 14,
    masks = 15,
    mask_draws = 16,
};

inline constexpr std::size_t table_count = 17U;

// The entries of each table, as the reader counts them before it writes.
struct Counts final {
    std::array<std::uint32_t, table_count> entries{};

    [[nodiscard]] std::uint32_t of(const Table table) const noexcept {
        const std::uint32_t value = entries[static_cast<std::size_t>(table)];
        return value;
    }
};

inline constexpr std::uint32_t drawing_magic = 0x44475653U; // "SVGD" little-endian
// 2: masks (the masks and mask draws tables, Draw::mask).
inline constexpr std::uint16_t drawing_version = 2U;

// The block's first bytes.
struct TableRun final {
    std::uint32_t offset{0U};
    std::uint32_t count{0U};
};

struct DrawingHeader final {
    std::uint32_t magic{drawing_magic};
    std::uint16_t version{drawing_version};
    // 0x0102 as written; a block from a host of the other byte order reads
    // 0x0201 and is refused.
    std::uint16_t byte_order{0x0102U};
    std::uint32_t bytes{0U};
    std::uint32_t reserved{0U};
    std::array<TableRun, table_count> tables{};
    Frame frame{};
    Diagnostics diagnostics{};
};

// The bytes a drawing with these counts takes: the header, then each table
// rounded up to block_alignment. 0 when it would exceed 4 GiB.
[[nodiscard]] std::size_t drawing_bytes(const Counts& counts) noexcept;

enum class OpenError : std::uint8_t {
    none = 0,
    // Shorter than its header or its own byte count, or misaligned.
    truncated = 1,
    bad_magic = 2,
    bad_version = 3,
    bad_byte_order = 4,
    // A table outside the block, overlapping another, or misaligned.
    bad_table = 5,
    // An index out of its table's range, a run past its end, a number that
    // is not finite, unbalanced group brackets, or a verb out of its set.
    bad_record = 6,
};

[[nodiscard]] std::string_view open_error_name(OpenError error) noexcept;

class Drawing final {
public:
    Drawing() noexcept = default;

    // Validates `block` and borrows it. An empty drawing is returned with
    // the error otherwise.
    [[nodiscard]] static Drawing open(std::span<const std::byte> block, OpenError& error) noexcept;

    [[nodiscard]] bool valid() const noexcept { return header_ != nullptr; }
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return bytes_; }

    [[nodiscard]] std::span<const Verb> verbs() const noexcept;
    [[nodiscard]] std::span<const Point> points() const noexcept;
    [[nodiscard]] std::span<const Path> paths() const noexcept;
    [[nodiscard]] std::span<const Map> maps() const noexcept;
    [[nodiscard]] std::span<const Paint> paints() const noexcept;
    [[nodiscard]] std::span<const Stroke> strokes() const noexcept;
    [[nodiscard]] std::span<const Draw> draws() const noexcept;
    [[nodiscard]] std::span<const Gradient> gradients() const noexcept;
    [[nodiscard]] std::span<const Stop> stops() const noexcept;
    [[nodiscard]] std::span<const std::uint32_t> samples() const noexcept;
    [[nodiscard]] std::span<const Clip> clips() const noexcept;
    [[nodiscard]] std::span<const ClipShape> clip_shapes() const noexcept;
    [[nodiscard]] std::span<const Slot> slots() const noexcept;
    [[nodiscard]] std::span<const Label> labels() const noexcept;
    [[nodiscard]] std::string_view names() const noexcept;
    [[nodiscard]] std::span<const Mask> masks() const noexcept;
    // Every mask's content with its brackets; mask_content gives one mask's.
    [[nodiscard]] std::span<const Draw> mask_draws() const noexcept;
    [[nodiscard]] std::span<const Draw> mask_content(std::uint32_t mask) const noexcept;

    // A run of the names table (offsets were checked by open()).
    [[nodiscard]] std::string_view name(std::uint32_t offset, std::uint32_t bytes) const noexcept;
    [[nodiscard]] std::string_view slot_name(std::uint32_t slot) const noexcept;

    // A path's verbs and points.
    [[nodiscard]] std::span<const Verb> path_verbs(std::uint32_t path) const noexcept;
    [[nodiscard]] std::span<const Point> path_points(std::uint32_t path) const noexcept;
    // A gradient's stops, and its ramp (empty with a slot among its stops).
    [[nodiscard]] std::span<const Stop> gradient_stops(std::uint32_t gradient) const noexcept;
    [[nodiscard]] std::span<const std::uint32_t> gradient_samples(std::uint32_t gradient) const noexcept;

    [[nodiscard]] const Frame& frame() const noexcept;
    [[nodiscard]] const Diagnostics& diagnostics() const noexcept;

private:
    template <typename Record>
    [[nodiscard]] std::span<const Record> table(Table which) const noexcept;

    std::span<const std::byte> bytes_{};
    const DrawingHeader* header_{nullptr};
};

// The map from the drawing's user space to a viewport of `width` x
// `height` pixels at the origin, by the frame's viewBox and
// preserveAspectRatio (SVG 1.1 7.8). Without a viewBox, the identity scaled
// so the intrinsic size fills the viewport.
[[nodiscard]] Map frame_map(const Frame& frame, float width, float height) noexcept;

// a then b: the map that applies `first`, then `second`.
[[nodiscard]] Map multiply(const Map& second, const Map& first) noexcept;
[[nodiscard]] Point apply(const Map& map, Point point) noexcept;
// The box bounding `box`'s four corners through `map`.
[[nodiscard]] Box apply(const Map& map, const Box& box) noexcept;

// Straight colour times opacity into the ramp's premultiplied word.
[[nodiscard]] std::uint32_t premultiplied_word(Colour colour) noexcept;

// Samples a ramp for `stops` (sorted, offsets within [0, 1]) into `samples`,
// which holds ramp_sample_count(stops.size()) words, in `interpolation`
// space; `colours` gives each stop's straight colour (a consumer passes the
// stops' own colours, or slot stops filled with the theme's). Returns false
// when the sizes do not agree.
[[nodiscard]] constexpr std::size_t ramp_sample_count(const std::size_t stops) noexcept {
    const std::size_t count = stops < 2U ? stops : (stops - 1U) * (static_cast<std::size_t>(ramp_steps) + 1U);
    return count;
}
[[nodiscard]] bool sample_ramp(std::span<const Colour> colours, Interpolation interpolation,
                               std::span<std::uint32_t> samples) noexcept;

} // namespace stx_svg
