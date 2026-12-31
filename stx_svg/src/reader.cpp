// stx_svg::Reader (include/stx_svg/reader.hpp): the steps, the work block,
// and the walk that counts and then writes a drawing.

#include "stx_svg/reader.hpp"

#include "style.hpp"
#include "values.hpp"

#include "stxlib/path_data.hpp"
#include "stxlib/text.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/textlayout.hpp"
#include "stxlib/unicode_properties.hpp"
#include "stxlib/view.hpp"
#include "stxlib/xml.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <new>
#include <type_traits>

namespace stx_svg {

namespace detail {

namespace xml = stxlib::xml;

enum class Tag : std::uint8_t {
    text_node = 0,
    svg,
    g,
    defs,
    use,
    symbol,
    switch_group,
    anchor,
    path,
    rect,
    circle,
    ellipse,
    line,
    polyline,
    polygon,
    linear_gradient,
    radial_gradient,
    stop,
    clip_path,
    solid_color,
    style,
    // Not drawn, never counted: title, desc, metadata, and elements of
    // other namespaces (editor data).
    quiet,
    text,
    image,
    pattern,
    marker,
    mask,
    filter,
    foreign_object,
    animation,
    script,
    unknown,
};

struct TagName final {
    std::string_view name;
    Tag tag;
};

constexpr std::array<TagName, 55> tag_names{{
    {"svg", Tag::svg},
    {"g", Tag::g},
    {"defs", Tag::defs},
    {"use", Tag::use},
    {"symbol", Tag::symbol},
    {"switch", Tag::switch_group},
    {"a", Tag::anchor},
    {"path", Tag::path},
    {"rect", Tag::rect},
    {"circle", Tag::circle},
    {"ellipse", Tag::ellipse},
    {"line", Tag::line},
    {"polyline", Tag::polyline},
    {"polygon", Tag::polygon},
    {"linearGradient", Tag::linear_gradient},
    {"radialGradient", Tag::radial_gradient},
    {"stop", Tag::stop},
    {"clipPath", Tag::clip_path},
    {"solidColor", Tag::solid_color},
    {"style", Tag::style},
    {"title", Tag::quiet},
    {"desc", Tag::quiet},
    {"metadata", Tag::quiet},
    {"text", Tag::text},
    {"tspan", Tag::text},
    {"textPath", Tag::text},
    {"textArea", Tag::text},
    {"tbreak", Tag::text},
    {"altGlyph", Tag::text},
    // SVG fonts: read by inspect() into the font tables, never walked.
    {"font", Tag::quiet},
    {"font-face", Tag::quiet},
    {"font-face-src", Tag::quiet},
    {"font-face-uri", Tag::quiet},
    {"font-face-name", Tag::quiet},
    {"font-face-format", Tag::quiet},
    {"glyph", Tag::quiet},
    {"missing-glyph", Tag::quiet},
    {"hkern", Tag::quiet},
    {"vkern", Tag::quiet},
    {"altGlyphDef", Tag::quiet},
    {"glyphRef", Tag::quiet},
    {"image", Tag::image},
    {"pattern", Tag::pattern},
    {"marker", Tag::marker},
    {"mask", Tag::mask},
    {"filter", Tag::filter},
    {"foreignObject", Tag::foreign_object},
    {"animate", Tag::animation},
    {"set", Tag::animation},
    {"animateTransform", Tag::animation},
    {"animateMotion", Tag::animation},
    {"animateColor", Tag::animation},
    {"discard", Tag::animation},
    {"script", Tag::script},
    {"handler", Tag::script},
}};

Tag classify(std::string_view name) noexcept {
    if (name.substr(0U, 4U) == "svg:") name = name.substr(4U);
    for (const TagName& entry : tag_names) {
        if (entry.name == name) return entry.tag;
    }
    if (name == "listener" || name == "audio" || name == "video" || name == "prefetch") return Tag::script;
    // Filter primitives sit inside a filter, which is skipped whole.
    if (name.find(':') != std::string_view::npos) return Tag::quiet;
    return Tag::unknown;
}

// The text elements, told apart by name (all are Tag::text).
enum class TextKind : std::uint8_t {
    none = 0,
    text,
    tspan,
    text_path,
    text_area,
    tbreak,
};

// The parts of an SVG font the census counts.
enum class FontPart : std::uint8_t {
    none = 0,
    font,
    glyph,
    kern,
};

TextKind text_kind(std::string_view name) noexcept {
    if (name.substr(0U, 4U) == "svg:") name = name.substr(4U);
    TextKind kind = TextKind::none;
    if (name == "text") {
        kind = TextKind::text;
    } else if (name == "tspan" || name == "altGlyph") {
        // altGlyph draws its own characters: the glyph it names is an
        // alternative a reader may ignore (SVG 1.1 10.14).
        kind = TextKind::tspan;
    } else if (name == "textPath") {
        kind = TextKind::text_path;
    } else if (name == "textArea") {
        kind = TextKind::text_area;
    } else if (name == "tbreak") {
        kind = TextKind::tbreak;
    }
    return kind;
}

bool is_shape(const Tag tag) noexcept {
    const bool shape = tag == Tag::path || tag == Tag::rect || tag == Tag::circle || tag == Tag::ellipse ||
                       tag == Tag::line || tag == Tag::polyline || tag == Tag::polygon;
    return shape;
}

bool is_gradient(const Tag tag) noexcept {
    const bool gradient = tag == Tag::linear_gradient || tag == Tag::radial_gradient;
    return gradient;
}

struct IdEntry final {
    std::string_view id{};
    std::uint32_t node{0U};
};

struct IdOrder final {
    bool operator()(const IdEntry& left, const IdEntry& right) const noexcept {
        if (left.id != right.id) return left.id < right.id;
        return left.node < right.node;
    }
};

// A shape's path, written once whatever the number of uses.
struct PathEntry final {
    std::uint32_t node{0U};
    std::uint32_t path{no_index};
    Box box{};
    bool done{false};
};

enum class GradientState : std::uint8_t {
    unresolved = 0,
    gradient = 1,
    // No stops: paints nothing.
    none = 2,
    // A zero-length vector or radius: the last stop's colour.
    last_stop = 3,
};

struct GradientEntry final {
    std::uint32_t node{0U};
    GradientState state{GradientState::unresolved};
    std::uint32_t gradient{no_index};
    bool bounding_box_units{true};
    Map transform{};
    Colour last_colour{};
    std::uint32_t last_slot{no_index};
    float last_opacity{1.0F};
};

enum class FrameKind : std::uint8_t {
    container = 0,
    use = 1,
    // A mask's content, written to the mask draws table.
    mask_content = 2,
};

// A mask resolved for an element (Walker::mask_for), its content still to
// be written after the element: the record, the mask element and the map
// its content is drawn through.
struct PendingMask final {
    std::uint32_t record{no_index};
    std::uint32_t node{0U};
    Map content_map{};
};

// The x, y, dx, dy and rotate lists, in that order (SVG 1.1 10.5).
inline constexpr std::array<std::string_view, 5> place_keys{"x", "y", "dx", "dy", "rotate"};

// How many values a position list holds.
inline std::size_t list_count(const std::string_view values) noexcept {
    std::size_t count = 0U;
    bool inside = false;
    for (const char character : values) {
        const bool separator = character == ',' || character == ' ' || character == '\t' || character == '\r' ||
                               character == '\n';
        if (!separator && !inside) ++count;
        inside = !separator;
    }
    return count;
}

// A text element's lists as read once (ReaderTables::text_lists, at
// inspect): how many values each holds.
struct TextLists final {
    std::array<std::uint32_t, 5> tokens{};
};

// Where a frame's run placing has reached in one of its element's lists:
// the list (empty for none), the part not yet read, the entry it starts
// at, and the last value read before it. Runs place an element's
// characters in order, so each run resumes where the last stopped and a
// list is read once a frame, not once a run.
struct PlaceCursor final {
    std::string_view list{};
    std::string_view rest{};
    std::uint32_t tokens{0U};
    std::int64_t index{0};
    float last{0.0F};
    bool any{false};
};

struct WalkFrame final {
    std::uint32_t node{0U};
    // The next child to visit; 0 for none (node 0 is the root, never a
    // child).
    std::uint32_t next{0U};
    Style style{};
    Map map{};
    float viewport_width{100.0F};
    float viewport_height{100.0F};
    std::uint32_t use_depth{0U};
    std::uint32_t use_target{0U};
    FrameKind kind{FrameKind::container};
    bool group_open{false};
    // A container's mask, written when the container closes; for a
    // mask_content frame, the mask being written.
    PendingMask mask{};
    bool single{false};
    bool switch_group{false};
    bool switch_taken{false};
    bool selected{false};
    bool text_content{false};
    // Text content (Walker::open_text): the element's first character in
    // its text element, the textPath its runs follow (no_index for none),
    // its textLength record (no_index for none) with the length and
    // lengthAdjust, and for a textArea its box (a width or height of 0 is
    // auto) and its first segment.
    std::uint32_t first_character{0U};
    std::uint32_t text_path{no_index};
    std::uint32_t length_record{no_index};
    float target_length{0.0F};
    bool stretch{false};
    bool area{false};
    float area_x{0.0F};
    float area_y{0.0F};
    float area_width{0.0F};
    float area_height{0.0F};
    std::uint32_t first_segment{0U};
    // The element begins text (text or textArea).
    bool text_root{false};
    // Its position lists (Walker::place_list).
    std::array<PlaceCursor, 5> places{};
};

// One character's place in its text element: the x, y, dx, dy and rotate
// lists of the element holding it and of its ancestors, the nearest list
// that reaches the character first (SVG 1.1 10.5). `set` holds a place_
// bit for each that one did.
struct CharacterPlace final {
    float x{0.0F};
    float y{0.0F};
    float dx{0.0F};
    float dy{0.0F};
    float rotation{0.0F};
    std::uint8_t set{0U};
};

inline constexpr std::uint8_t place_x = 1U;
inline constexpr std::uint8_t place_y = 2U;
inline constexpr std::uint8_t place_dx = 4U;
inline constexpr std::uint8_t place_dy = 8U;
inline constexpr std::uint8_t place_rotate = 16U;

// What the lengths walk measures for one textLength element: its natural
// advance and its characters.
struct LengthEntry final {
    float natural{0.0F};
    std::uint32_t characters{0U};
};

// One piece of a textArea's text, in order: a word up to a break
// opportunity (UAX #14), one space, or a tbreak. The widths walk measures
// it and, when its textArea closes, gives it a line and a place (x, y:
// the baseline origin in the textArea's user space); segment_shown marks
// what fits.
struct Segment final {
    float width{0.0F};
    float ascent{0.0F};
    float descent{0.0F};
    float x{0.0F};
    float y{0.0F};
    std::uint32_t line{0U};
    // Its run of bidi pieces (Part), no_index for none.
    std::uint32_t part{no_index};
    std::uint8_t flags{0U};
};

// One call's text in a paragraph (a chunk's run, a textArea's segment):
// where the levels walk put it in the paragraph text (no_index when it did
// not fit, and the run is laid out as one piece at the pen), and its
// pieces of one bidi level.
struct Part final {
    std::uint32_t buffer{no_index};
    std::uint32_t bytes{0U};
    std::uint32_t characters{0U};
    std::uint32_t first_piece{0U};
    std::uint32_t pieces{0U};
    // The Arabic joining type of the nearest non-transparent character
    // before and after the part in its paragraph (0, none, at its ends),
    // so a run's first and last letters join across element boundaries.
    std::uint8_t join_before{0U};
    std::uint8_t join_after{0U};
};

// Characters of one bidi level within a part: its bytes and characters
// from the part's start, its width (the widths walk), and where it begins
// along its chunk (from the chunk's start) or its textArea line (in the
// textArea's user space), in visual order.
struct Piece final {
    std::uint32_t byte{0U};
    std::uint32_t bytes{0U};
    std::uint32_t character{0U};
    std::uint32_t characters{0U};
    float width{0.0F};
    float offset{0.0F};
    std::uint8_t level{0U};
};

// An SVG font (SVG 1.1 20): its font-face's family and metrics in font
// units (y up), its default advances, its glyphs [first_glyph,
// first_glyph + glyph_count) in document order and its missing-glyph, and
// its kerning pairs.
struct SvgFont final {
    std::uint32_t node{no_index};
    std::string_view family{};
    float units{1000.0F};
    float ascent{800.0F};
    float descent{200.0F};
    float horizontal_advance{0.0F};
    float vertical_advance{1000.0F};
    float vertical_origin_x{0.0F};
    float vertical_origin_y{800.0F};
    float underline_position{-100.0F};
    float underline_thickness{50.0F};
    float strike_position{300.0F};
    float strike_thickness{50.0F};
    float overline_position{800.0F};
    float overline_thickness{50.0F};
    std::uint32_t missing{no_index};
    std::uint32_t first_glyph{0U};
    std::uint32_t glyph_count{0U};
    std::uint32_t first_kern{0U};
    std::uint32_t kern_count{0U};
    // Its kerning index (read_fonts): the u1 and g1 entries sorted by key,
    // the u2 and g2 entries by kern, the u1 ranges in kern order and the
    // u2 ranges by kern.
    std::uint32_t first_left_key{0U};
    std::uint32_t left_key_count{0U};
    std::uint32_t first_right_key{0U};
    std::uint32_t right_key_count{0U};
    std::uint32_t first_left_range{0U};
    std::uint32_t left_range_count{0U};
    std::uint32_t first_right_range{0U};
    std::uint32_t right_range_count{0U};
};

// arabic-form: 0 for none (any form), then isolated, initial, medial,
// terminal. orientation: 0 for none, 1 h, 2 v.
struct SvgGlyph final {
    std::uint32_t node{no_index};
    std::string_view unicode{};
    std::string_view name{};
    std::string_view language{};
    float horizontal_advance{0.0F};
    float vertical_advance{1000.0F};
    float vertical_origin_x{0.0F};
    float vertical_origin_y{800.0F};
    std::uint8_t form{0U};
    std::uint8_t orientation{0U};
};

// One entry of a kern's u1, u2, g1 or g2 list naming a glyph: by its
// unicode text (kind 0) or its glyph name (kind 1); `kern` indexes
// ReaderTables::kerns.
struct KernKey final {
    std::string_view key{};
    std::uint32_t kern{0U};
    std::uint8_t kind{0U};
};

// A U+ range of a kern's u1 or u2 list.
struct KernRange final {
    std::uint32_t from{0U};
    std::uint32_t to{0U};
    std::uint32_t kern{0U};
};

struct SvgKern final {
    std::string_view u1{};
    std::string_view u2{};
    std::string_view g1{};
    std::string_view g2{};
    float k{0.0F};
    bool vertical{false};
};

// A glyph's index key: its unicode text's first four bytes (fewer when it
// is shorter), with their count above them. A text begins with a glyph's
// only if it begins with the glyph's key, so a lookup reads the buckets of
// its own first one to four bytes.
inline std::uint64_t glyph_key(const std::string_view unicode) noexcept {
    const std::size_t bytes = unicode.size() < 4U ? unicode.size() : 4U;
    std::uint64_t key = static_cast<std::uint64_t>(bytes) << 32U;
    for (std::size_t index = 0U; index < bytes; ++index) {
        key |= static_cast<std::uint64_t>(static_cast<unsigned char>(unicode[index])) << (8U * (3U - index));
    }
    return key;
}

// glyph_order's order: by key, then document order.
struct GlyphOrder final {
    std::span<const SvgGlyph> glyphs{};
    bool operator()(const std::uint32_t left, const std::uint32_t right) const noexcept {
        const std::uint64_t left_key = glyph_key(glyphs[left].unicode);
        const std::uint64_t right_key = glyph_key(glyphs[right].unicode);
        if (left_key != right_key) return left_key < right_key;
        return left < right;
    }
};

// The first position of `order` whose glyph's key is at least `key`
// (past it, with `upper`).
inline std::size_t glyph_bound(const std::span<const SvgGlyph> glyphs, const std::span<const std::uint32_t> order,
                               const std::uint64_t key, const bool upper) noexcept {
    std::size_t low = 0U;
    std::size_t high = order.size();
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2U;
        const std::uint64_t here = glyph_key(glyphs[order[middle]].unicode);
        if (here < key || (upper && here == key)) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return low;
}

// A font's first-side entries: by kind, key, then kern.
struct LeftKeyOrder final {
    bool operator()(const KernKey& left, const KernKey& right) const noexcept {
        if (left.kind != right.kind) return left.kind < right.kind;
        if (left.key != right.key) return left.key < right.key;
        return left.kern < right.kern;
    }
};

// A font's second-side entries: by kern, kind, then key.
struct RightKeyOrder final {
    bool operator()(const KernKey& left, const KernKey& right) const noexcept {
        if (left.kern != right.kern) return left.kern < right.kern;
        if (left.kind != right.kind) return left.kind < right.kind;
        return left.key < right.key;
    }
};

struct RangeOrder final {
    bool operator()(const KernRange& left, const KernRange& right) const noexcept {
        if (left.kern != right.kern) return left.kern < right.kern;
        return left.from < right.from;
    }
};

// The first first-side entry at or past (kind, key) (past it, with `upper`).
inline std::size_t key_bound(const std::span<const KernKey> keys, const std::uint8_t kind, const std::string_view key,
                             const bool upper) noexcept {
    std::size_t low = 0U;
    std::size_t high = keys.size();
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2U;
        const KernKey& here = keys[middle];
        const bool before = here.kind < kind || (here.kind == kind && here.key < key);
        const bool same = here.kind == kind && here.key == key;
        if (before || (upper && same)) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return low;
}

// Whether the second-side entries hold (kern, kind, key).
inline bool right_key_found(const std::span<const KernKey> keys, const std::uint32_t kern, const std::uint8_t kind,
                            const std::string_view key) noexcept {
    std::size_t low = 0U;
    std::size_t high = keys.size();
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2U;
        const KernKey& here = keys[middle];
        const bool before = here.kern < kern || (here.kern == kern && (here.kind < kind ||
                                                                      (here.kind == kind && here.key < key)));
        if (before) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    const bool found = low < keys.size() && keys[low].kern == kern && keys[low].kind == kind && keys[low].key == key;
    return found;
}

// Where an SVG font's glyph goes: its origin, its turn, the user units of
// a font unit (along the line, `along` times the glyph scale) and the
// glyph's own origin in font units (its vertical origin in vertical text).
struct GlyphPlace final {
    float x{0.0F};
    float y{0.0F};
    float cosine{1.0F};
    float sine{0.0F};
    float along{1.0F};
    float em{1.0F};
    float origin_x{0.0F};
    float origin_y{0.0F};
};

inline constexpr std::uint8_t segment_space = 1U;
inline constexpr std::uint8_t segment_break = 2U;
inline constexpr std::uint8_t segment_forced = 4U;
inline constexpr std::uint8_t segment_shown = 8U;

// The walks over a document, in order. A document with text and a
// provider takes the first three before the counting walk: levels (only
// when text may need bidi) collects each chunk's and textArea's text, asks
// the provider for its bidi levels and cuts its runs into pieces of one
// level; lengths (only with a textLength) measures each textLength
// element's natural advance; widths measures each text chunk's advance,
// its pieces and each textArea's segments, puts the pieces in visual
// order and lays out the textAreas' lines. The counting and the writing
// walks then place every run from those measures, so the two agree.
enum class Pass : std::uint8_t {
    levels = 0,
    lengths = 1,
    widths = 2,
    count = 3,
    write = 4,
};

struct SlotKey final {
    std::string_view name{};
    std::uint32_t index{no_index};
};

inline constexpr std::size_t slot_ceiling = 256U;

// A use or mask chain can require the full stack, even for a small file.
// Only pushed frames are live. The empty slot constructor touches no
// bytes, and a new push replaces a trivially destructible old frame.
union FrameSlot {
    WalkFrame frame;
    FrameSlot() noexcept {}
};
static_assert(std::is_trivially_destructible_v<WalkFrame>);

struct Frames final {
    std::span<FrameSlot> slots{};
    [[nodiscard]] WalkFrame& operator[](std::size_t index) const noexcept { return slots[index].frame; }
};

// What inspect() lays out in the work block.
// A node's computed style and the parent style it was computed under, with
// what computing it skipped: a later visit under the same parent style
// takes it whole (Walker::compute_style). The style is a function of the
// node and its parent's style, so it is the same style.
struct StyleMemo final {
    bool computed{false};
    Style parent{};
    Style style{};
    Diagnostics skipped{};
};

struct ReaderTables final {
    std::span<Tag> tags{};
    // One a node that a walk can visit more than once (inside an element a
    // use can name, or inside a mask: memo_revisited), when the document has
    // a use or a mask; empty otherwise, where each visit computes.
    // style_slots holds, one a node, the node's memo or no_index.
    std::span<StyleMemo> styles{};
    std::span<std::uint32_t> style_slots{};
    // One a node when text is laid out (TextLists); empty otherwise.
    std::span<TextLists> text_lists{};
    // SVG font indexes (read_fonts): each font's glyphs sorted by the
    // first bytes of their unicode text (glyph_key), in its glyph range;
    // and its kerning entries.
    std::span<std::uint32_t> glyph_order{};
    std::span<KernKey> kern_keys{};
    std::span<KernRange> kern_ranges{};
    std::span<float> advances{};
    std::span<TextPosition> positions{};
    std::span<CharacterPlace> places{};
    std::span<LengthEntry> lengths{};
    std::span<Segment> segments{};
    // One run's text after white-space handling, and for a textArea's run
    // the line-break opportunity after each of its bytes.
    std::span<char> scratch{};
    std::span<stxlib::textlayout::LineBreak> breaks{};
    // Bidi: the runs and their pieces, one paragraph's text with its
    // formatting characters and its levels, and the pieces of one chunk or
    // line in visual order.
    std::span<Part> parts{};
    std::span<Piece> pieces{};
    std::span<char> bidi_text{};
    std::span<std::uint8_t> bidi_levels{};
    std::span<std::uint32_t> order{};
    // SVG fonts.
    std::span<SvgFont> fonts{};
    std::span<SvgGlyph> glyphs{};
    std::span<SvgKern> kerns{};
    std::span<IdEntry> ids{};
    std::span<Rule> rules{};
    std::span<PathEntry> paths{};
    std::span<GradientEntry> gradients{};
    Frames frames{};
    std::span<stxlib::path_data::Verb> scratch_verbs{};
    std::span<stxlib::path_data::Point> scratch_points{};
    // What reading the style sheets skipped (unsupported selectors and
    // at-rules), added to the drawing's diagnostics when it is written.
    Diagnostics rule_diagnostics{};
};

std::string_view view_of(const stxlib::TextView text) noexcept {
    const std::string_view view(text.data(), text.count());
    return view;
}

std::size_t rounded16(const std::size_t bytes) noexcept {
    const std::size_t rounded = (bytes + 15U) & ~static_cast<std::size_t>(15U);
    return rounded;
}

std::size_t rounded8(const std::size_t bytes) noexcept {
    const std::size_t rounded = (bytes + 7U) & ~static_cast<std::size_t>(7U);
    return rounded;
}

xml::Limits xml_limits(const std::size_t input, const Limits& limits) noexcept {
    xml::Limits result{};
    result.maximum_input_bytes = input == 0U ? 1U : input;
    result.maximum_depth = limits.depth;
    result.maximum_elements = limits.elements;
    result.maximum_attributes_per_element = 256U;
    result.maximum_name_bytes = 256U;
    result.maximum_value_bytes = limits.value_bytes < result.maximum_input_bytes ? limits.value_bytes
                                                                                : result.maximum_input_bytes;
    result.maximum_expansion_bytes = result.maximum_input_bytes;
    return result;
}

// A drawing consumes decoded values and links, never source spans.
// The XML reader computes refusal positions independently of the two
// optional location tables. Keep sizing and construction on one plan.
xml::StorageLimits drawing_storage(const xml::Limits& limits) noexcept {
    xml::StorageLimits plan = xml::storage_limits_for(limits, xml::ReadMode::lenient);
    plan.locations = false;
    return plan;
}

bool valid_limits(const Limits& limits) noexcept {
    const bool valid = limits.input_bytes != 0U && limits.depth != 0U && limits.depth <= xml::depth_ceiling &&
                       limits.elements != 0U && limits.value_bytes != 0U && limits.slots <= slot_ceiling &&
                       limits.group_depth != 0U && limits.visits != 0U;
    return valid;
}

// Queries on the document by node index.
class Nodes final {
public:
    explicit Nodes(const xml::Document& document) noexcept : document_(&document) {}

    [[nodiscard]] bool element(const std::uint32_t node) const noexcept {
        const bool result = (*document_).is_element(xml::NodeRef{node});
        return result;
    }
    [[nodiscard]] std::string_view name(const std::uint32_t node) const noexcept {
        const std::string_view result = view_of((*document_).name(xml::NodeRef{node}));
        return result;
    }
    [[nodiscard]] std::string_view text(const std::uint32_t node) const noexcept {
        const std::string_view result = view_of((*document_).text(xml::NodeRef{node}));
        return result;
    }
    [[nodiscard]] std::size_t attribute_count(const std::uint32_t node) const noexcept {
        const std::size_t count = (*document_).attribute_count(xml::NodeRef{node});
        return count;
    }
    [[nodiscard]] std::string_view attribute_name(const std::uint32_t node, const std::size_t index) const noexcept {
        const std::string_view result = view_of((*document_).attribute_name(xml::NodeRef{node}, index));
        return result;
    }
    [[nodiscard]] std::string_view attribute_value(const std::uint32_t node, const std::size_t index) const noexcept {
        const std::string_view result = view_of((*document_).attribute_value(xml::NodeRef{node}, index));
        return result;
    }
    // The attribute's value; `found` false (and empty) without it.
    [[nodiscard]] std::string_view attribute(const std::uint32_t node, const std::string_view wanted,
                                             bool& found) const noexcept {
        const std::size_t count = attribute_count(node);
        for (std::size_t index = 0U; index < count; ++index) {
            if (attribute_name(node, index) == wanted) {
                found = true;
                const std::string_view value = attribute_value(node, index);
                return value;
            }
        }
        found = false;
        return std::string_view();
    }
    [[nodiscard]] std::string_view attribute(const std::uint32_t node, const std::string_view wanted) const noexcept {
        bool found = false;
        const std::string_view value = attribute(node, wanted, found);
        return value;
    }
    [[nodiscard]] std::string_view href(const std::uint32_t node) const noexcept {
        bool found = false;
        std::string_view value = attribute(node, "href", found);
        if (!found) value = attribute(node, "xlink:href", found);
        return value;
    }
    [[nodiscard]] std::uint32_t first_child(const std::uint32_t node) const noexcept {
        const stxlib::Optional<xml::NodeRef> child = (*document_).first_child(xml::NodeRef{node});
        const xml::NodeRef* const ref = child.value();
        const std::uint32_t result = ref == nullptr ? 0U : (*ref).index;
        return result;
    }
    [[nodiscard]] std::uint32_t next_sibling(const std::uint32_t node) const noexcept {
        const stxlib::Optional<xml::NodeRef> sibling = (*document_).next_sibling(xml::NodeRef{node});
        const xml::NodeRef* const ref = sibling.value();
        const std::uint32_t result = ref == nullptr ? 0U : (*ref).index;
        return result;
    }
    [[nodiscard]] std::size_t node_count() const noexcept { return (*document_).node_count(); }
    // The element holding `node`; no_index for the root.
    [[nodiscard]] std::uint32_t parent(const std::uint32_t node) const noexcept {
        const stxlib::Optional<xml::NodeRef> holder = (*document_).parent(xml::NodeRef{node});
        const xml::NodeRef* const ref = holder.value();
        const std::uint32_t result = ref == nullptr ? no_index : (*ref).index;
        return result;
    }

private:
    const xml::Document* document_;
};

// The counts of one table's limit.
ReadError table_refusal(const Table table) noexcept {
    ReadError error = ReadError::draws_exceeded;
    switch (table) {
    case Table::verbs: error = ReadError::verbs_exceeded; break;
    case Table::points: error = ReadError::points_exceeded; break;
    case Table::gradients:
    case Table::stops:
    case Table::samples: error = ReadError::gradients_exceeded; break;
    case Table::slots: error = ReadError::slots_exceeded; break;
    case Table::names: error = ReadError::names_exceeded; break;
    default: break;
    }
    return error;
}

std::uint32_t capped(const std::uint64_t value) noexcept {
    const std::uint32_t result = value > 0xFFFFFFF0ULL ? 0xFFFFFFF0U : static_cast<std::uint32_t>(value);
    return result;
}

Box union_box(const Box& left, const Box& right) noexcept {
    if (left.left > left.right) return right;
    if (right.left > right.right) return left;
    const Box result{left.left < right.left ? left.left : right.left, left.top < right.top ? left.top : right.top,
                     left.right > right.right ? left.right : right.right,
                     left.bottom > right.bottom ? left.bottom : right.bottom};
    return result;
}

Box widened(const Box& box, const float by) noexcept {
    if (box.left > box.right) return box;
    const Box result{box.left - by, box.top - by, box.right + by, box.bottom + by};
    return result;
}

Map translation(const float x, const float y) noexcept {
    const Map map{1.0F, 0.0F, 0.0F, 1.0F, x, y};
    return map;
}

// The walk: one function, counting (inspect) or writing (write).
class Walker final {
public:
    Walker(const xml::Document& document, ReaderTables& tables, const Limits& limits, const Pass pass,
           std::span<std::byte> block, const Counts& capacity, ReadOptions options) noexcept
        : nodes_(document), tables_(tables), limits_(limits), counting_(pass != Pass::write), block_(block),
          capacity_(capacity), options_(options), pass_(pass) {
        const std::uint64_t draws = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::verbs)] = limits.verbs;
        table_limits_[static_cast<std::size_t>(Table::points)] = limits.points;
        table_limits_[static_cast<std::size_t>(Table::paths)] = capped(draws * 2U);
        table_limits_[static_cast<std::size_t>(Table::maps)] = capped(draws * 2U);
        table_limits_[static_cast<std::size_t>(Table::paints)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::strokes)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::draws)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::gradients)] = limits.gradients;
        table_limits_[static_cast<std::size_t>(Table::stops)] = capped(static_cast<std::uint64_t>(limits.gradients) *
                                                                       maximum_stops);
        table_limits_[static_cast<std::size_t>(Table::samples)] = capped(
            static_cast<std::uint64_t>(limits.gradients) * ramp_sample_count(maximum_stops));
        table_limits_[static_cast<std::size_t>(Table::clips)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::clip_shapes)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::slots)] = limits.slots;
        table_limits_[static_cast<std::size_t>(Table::labels)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::names)] = limits.name_bytes;
        table_limits_[static_cast<std::size_t>(Table::masks)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::mask_draws)] = limits.draws;
        if (!counting_) {
            std::size_t offset = rounded8(sizeof(DrawingHeader));
            for (std::size_t index = 0U; index < table_count; ++index) {
                offsets_[index] = offset;
                offset += rounded8(static_cast<std::size_t>(capacity.entries[index]) * record_size(index));
            }
        }
    }

    [[nodiscard]] ReadError run() noexcept;

    [[nodiscard]] const Counts& counts() const noexcept { return counts_; }
    [[nodiscard]] const Diagnostics& diagnostics() const noexcept { return diagnostics_; }
    [[nodiscard]] const stx_svg::Frame& frame() const noexcept { return frame_; }
    [[nodiscard]] std::size_t offset(const std::size_t table) const noexcept { return offsets_[table]; }

private:
    static std::size_t record_size(const std::size_t table) noexcept {
        constexpr std::array<std::size_t, table_count> sizes{
            sizeof(Verb),  sizeof(Point),     sizeof(Path), sizeof(Map),   sizeof(Paint),
            sizeof(Stroke), sizeof(Draw),     sizeof(Gradient), sizeof(Stop), sizeof(std::uint32_t),
            sizeof(Clip),  sizeof(ClipShape), sizeof(Slot), sizeof(Label), sizeof(char),
            sizeof(Mask),  sizeof(Draw)};
        return sizes[table];
    }

    // Takes `count` entries of `table`, returning the first's index, or
    // no_index with error_ set.
    std::uint32_t reserve(const Table table, const std::uint32_t count) noexcept {
        if (error_ != ReadError::none) return no_index;
        const std::size_t index = static_cast<std::size_t>(table);
        const std::uint64_t first = counts_.entries[index];
        const std::uint64_t end = first + count;
        if (end > table_limits_[index]) {
            error_ = table_refusal(table);
            return no_index;
        }
        if (!counting_ && end > capacity_.entries[index]) {
            error_ = ReadError::internal;
            return no_index;
        }
        counts_.entries[index] = static_cast<std::uint32_t>(end);
        return static_cast<std::uint32_t>(first);
    }

    // The storage of entry `at` of `table` (writing only).
    template <typename Record>
    Record* record_at(const Table table, const std::uint32_t at) noexcept {
        std::byte* const base = block_.data() + offsets_[static_cast<std::size_t>(table)];
        Record* const record = reinterpret_cast<Record*>(base) + at;
        return record;
    }

    template <typename Record>
    std::uint32_t append(const Table table, const Record& record) noexcept {
        const std::uint32_t at = reserve(table, 1U);
        if (at == no_index) return no_index;
        if (!counting_) std::memcpy(record_at<Record>(table, at), &record, sizeof(Record));
        return at;
    }

    std::uint32_t append_name(const std::string_view text) noexcept {
        const std::uint32_t at = reserve(Table::names, static_cast<std::uint32_t>(text.size()));
        if (at == no_index) return no_index;
        if (!counting_ && !text.empty()) std::memcpy(record_at<char>(Table::names, at), text.data(), text.size());
        return at;
    }

    void fail(const ReadError error) noexcept {
        if (error_ == ReadError::none) error_ = error;
    }

    void skip(const Skipped kind) noexcept { count_skipped(diagnostics_, kind); }

    float length(const std::uint32_t node, const std::string_view name, const Axis axis, const float fallback,
                 const float width, const float height) noexcept {
        bool found = false;
        const std::string_view text = nodes_.attribute(node, name, found);
        if (!found) return fallback;
        Length value{};
        if (!parse_length(text, value)) {
            skip(Skipped::invalid_value);
            return fallback;
        }
        bool font_relative = false;
        float result = fallback;
        if (!narrowed(resolve_length(value, width, height, axis, font_relative), result)) {
            skip(Skipped::invalid_value);
            return fallback;
        }
        if (font_relative) skip(Skipped::font_relative_length);
        return result;
    }

    // A length beyond float's range resolves to 0, skipped as invalid.
    float resolved(const Length& value, const Axis axis, const float width, const float height) noexcept {
        bool font_relative = false;
        float result = 0.0F;
        if (!narrowed(resolve_length(value, width, height, axis, font_relative), result)) {
            skip(Skipped::invalid_value);
            return 0.0F;
        }
        if (font_relative) skip(Skipped::font_relative_length);
        return result;
    }

    Map transform_of(const std::uint32_t node, const std::string_view attribute) noexcept {
        bool found = false;
        const std::string_view text = nodes_.attribute(node, attribute, found);
        Map map{};
        if (found && !parse_transform(text, map)) skip(Skipped::invalid_value);
        return map;
    }

    std::uint32_t find_id(const std::string_view id) const noexcept {
        const std::span<const IdEntry> ids = tables_.ids;
        std::size_t low = 0U;
        std::size_t high = ids.size();
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2U;
            if (ids[middle].id < id) {
                low = middle + 1U;
            } else {
                high = middle;
            }
        }
        if (low < ids.size() && ids[low].id == id) return ids[low].node;
        return no_index;
    }

    // An element path from the root: XPath's child steps, each an element
    // name and its 1-based position among the siblings of that name ("/svg/g[2]/path",
    // the position 1 when left out). no_index for a path that names nothing
    // or does not parse.
    std::uint32_t find_path(std::string_view path) const noexcept {
        std::uint32_t node = no_index;
        while (!path.empty()) {
            if (path.front() != '/') return no_index;
            path.remove_prefix(1U);
            const std::size_t end = path.find('/');
            std::string_view step = path.substr(0U, end);
            path = end == std::string_view::npos ? std::string_view() : path.substr(end);
            std::uint32_t position = 1U;
            const std::size_t open = step.find('[');
            if (open != std::string_view::npos) {
                if (step.back() != ']' || open + 2U > step.size() - 1U) return no_index;
                const std::string_view digits = step.substr(open + 1U, step.size() - open - 2U);
                position = 0U;
                for (const char digit : digits) {
                    if (digit < '0' || digit > '9' || position > 100000U) return no_index;
                    position = position * 10U + static_cast<std::uint32_t>(digit - '0');
                }
                step = step.substr(0U, open);
            }
            if (step.empty() || position == 0U) return no_index;
            if (node == no_index) {
                // The first step names the root element.
                if (position != 1U || nodes_.name(0U) != step) return no_index;
                node = 0U;
                continue;
            }
            std::uint32_t found = no_index;
            for (std::uint32_t child = nodes_.first_child(node); child != 0U; child = nodes_.next_sibling(child)) {
                if (!nodes_.element(child) || nodes_.name(child) != step) continue;
                --position;
                if (position == 0U) {
                    found = child;
                    break;
                }
            }
            if (found == no_index) return no_index;
            node = found;
        }
        return node;
    }

    // With an element selected, whether walking `node` can draw any of it:
    // the selected element itself, an element holding it, or a use whose
    // target is one of those. The rest of the document is neither walked
    // nor counted, so an item's drawing depends on the item, the elements
    // holding it and what they reference, and on nothing else.
    bool leads_to_selection(const std::uint32_t node, const Tag tag) const noexcept {
        std::uint32_t target = node;
        if (tag == Tag::use) {
            std::string_view id{};
            target = parse_href(nodes_.href(node), id) ? find_id(id) : no_index;
            if (target == no_index) return false;
        }
        for (std::uint32_t at = selected_; at != no_index; at = nodes_.parent(at)) {
            if (at == node || at == target) return true;
        }
        return false;
    }

    // The node's style under `parent`: remembered per node, so a visit
    // under the parent style of the last one (every use instance of an
    // unstyled use) costs no reading of the node's declarations. What the
    // computation skipped is counted again at each visit, as before.
    void compute_style(const std::uint32_t node, const Style& parent, Style& style) noexcept {
        const std::uint32_t slot = node < tables_.style_slots.size() ? tables_.style_slots[node] : no_index;
        if (slot == no_index) {
            compute_style_once(node, parent, style);
            return;
        }
        StyleMemo& memo = tables_.styles[slot];
        if (!memo.computed || !same_style(memo.parent, parent)) {
            const Diagnostics before = diagnostics_;
            compute_style_once(node, parent, memo.style);
            for (std::size_t kind = 0U; kind < memo.skipped.counts.size(); ++kind) {
                memo.skipped.counts[kind] = diagnostics_.counts[kind] - before.counts[kind];
                diagnostics_.counts[kind] = before.counts[kind];
            }
            memo.parent = parent;
            memo.computed = true;
        }
        for (std::size_t kind = 0U; kind < memo.skipped.counts.size(); ++kind) {
            std::uint32_t& count = diagnostics_.counts[kind];
            const std::uint32_t room = 0xFFFFFFFFU - count;
            count = memo.skipped.counts[kind] < room ? count + memo.skipped.counts[kind] : 0xFFFFFFFFU;
        }
        style = memo.style;
    }

    void compute_style_once(const std::uint32_t node, const Style& parent, Style& style) noexcept {
        style = inherit_from(parent);
        const std::size_t count = nodes_.attribute_count(node);
        std::string_view id{};
        std::string_view classes{};
        std::string_view inline_style{};
        for (std::size_t index = 0U; index < count; ++index) {
            const std::string_view name = nodes_.attribute_name(node, index);
            const std::string_view value = nodes_.attribute_value(node, index);
            if (name == "id") {
                id = value;
            } else if (name == "class") {
                classes = value;
            } else if (name == "style") {
                inline_style = value;
            } else if (name == "xml:lang" || name == "lang") {
                // Inherited; an empty value is no language.
                style.in.text.language = trimmed(value);
            } else if (is_presentation_attribute(name)) {
                apply_declaration(style, parent, name, value, diagnostics_);
            }
        }
        if (!tables_.rules.empty()) {
            std::array<std::uint32_t, maximum_matches> matches{};
            std::string_view type = nodes_.name(node);
            if (type.substr(0U, 4U) == "svg:") type = type.substr(4U);
            const std::size_t matched = match_rules(tables_.rules, type, id, classes, matches, diagnostics_);
            for (std::size_t index = 0U; index < matched; ++index) {
                apply_declarations(style, parent, tables_.rules[matches[index]].block, diagnostics_);
            }
        }
        if (!inline_style.empty()) apply_declarations(style, parent, inline_style, diagnostics_);
    }

    std::uint32_t map_index(const Map& map) noexcept {
        if (have_last_map_ && same_map(map, last_map_)) return last_map_index_;
        const std::uint32_t index = append(Table::maps, map);
        last_map_ = map;
        last_map_index_ = index;
        have_last_map_ = index != no_index;
        return index;
    }

    std::uint32_t slot_index(const std::string_view name, const Colour fallback, const bool current) noexcept {
        for (std::size_t index = 0U; index < slot_count_; ++index) {
            if (slot_keys_[index].name == name) return slot_keys_[index].index;
        }
        if (slot_count_ >= slot_keys_.size()) {
            fail(ReadError::slots_exceeded);
            return no_index;
        }
        const std::uint32_t name_offset = append_name(name);
        Slot slot{};
        slot.name_offset = name_offset;
        slot.name_bytes = static_cast<std::uint32_t>(name.size());
        slot.fallback = fallback;
        slot.current_colour = current ? 1U : 0U;
        const std::uint32_t index = append(Table::slots, slot);
        if (index == no_index) return no_index;
        slot_keys_[slot_count_] = SlotKey{name, index};
        ++slot_count_;
        return index;
    }

    // A colour-only paint spec (a stop's or a solidColor's) as a colour or
    // a slot.
    void colour_or_slot(const PaintSpec& spec, const Colour current, Colour& colour, std::uint32_t& slot) noexcept {
        slot = no_index;
        colour = spec.colour;
        if (spec.kind == PaintSpecKind::current_colour) {
            colour = current;
            slot = slot_index("currentColor", current, true);
        } else if (spec.kind == PaintSpecKind::variable) {
            colour = fallback_colour(spec, current);
            slot = slot_index(spec.reference, colour, false);
        }
    }

    static Colour fallback_colour(const PaintSpec& spec, const Colour current) noexcept {
        Colour colour{0U, 0U, 0U, 0U};
        if (spec.fallback_kind == PaintSpecKind::colour) colour = spec.fallback;
        if (spec.fallback_kind == PaintSpecKind::current_colour) colour = current;
        return colour;
    }

    std::uint32_t label_for(const std::uint32_t node) noexcept {
        bool has_id = false;
        bool has_class = false;
        const std::string_view id = nodes_.attribute(node, "id", has_id);
        const std::string_view classes = nodes_.attribute(node, "class", has_class);
        if (!has_id && !has_class) return no_index;
        Label label{};
        label.id_offset = append_name(id);
        label.id_bytes = static_cast<std::uint32_t>(id.size());
        label.class_offset = append_name(classes);
        label.class_bytes = static_cast<std::uint32_t>(classes.size());
        if (error_ != ReadError::none) return no_index;
        const std::uint32_t index = append(Table::labels, label);
        return index;
    }

    PathEntry* path_entry(const std::uint32_t node) noexcept {
        const std::span<PathEntry> paths = tables_.paths;
        std::size_t low = 0U;
        std::size_t high = paths.size();
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2U;
            if (paths[middle].node < node) {
                low = middle + 1U;
            } else {
                high = middle;
            }
        }
        if (low < paths.size() && paths[low].node == node) return &paths[low];
        return nullptr;
    }

    GradientEntry* gradient_entry(const std::uint32_t node) noexcept {
        const std::span<GradientEntry> gradients = tables_.gradients;
        std::size_t low = 0U;
        std::size_t high = gradients.size();
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2U;
            if (gradients[middle].node < node) {
                low = middle + 1U;
            } else {
                high = middle;
            }
        }
        if (low < gradients.size() && gradients[low].node == node) return &gradients[low];
        return nullptr;
    }

    // Writes a path of the given verbs, its points written by the caller
    // through `points` (writing only); returns the path's index.
    std::uint32_t begin_path(const std::uint32_t verb_count, const std::uint32_t point_count, std::uint32_t& first_verb,
                             std::uint32_t& first_point) noexcept {
        first_verb = reserve(Table::verbs, verb_count);
        first_point = reserve(Table::points, point_count);
        if (first_verb == no_index || first_point == no_index) return no_index;
        return 0U;
    }

    void finish_path(PathEntry& entry, const std::uint32_t first_verb, const std::uint32_t verb_count,
                     const std::uint32_t first_point, const std::uint32_t point_count, const Box& box) noexcept {
        Path path{};
        path.first_verb = first_verb;
        path.verb_count = verb_count;
        path.first_point = first_point;
        path.point_count = point_count;
        path.box = box;
        entry.path = append(Table::paths, path);
        entry.box = box;
    }

    void put_verbs(const std::uint32_t first, const std::span<const Verb> verbs) noexcept {
        if (counting_) return;
        if (!verbs.empty()) {
            std::memcpy(record_at<Verb>(Table::verbs, first), verbs.data(), verbs.size_bytes());
        }
    }

    void put_points(const std::uint32_t first, const std::span<const Point> points) noexcept {
        if (counting_) return;
        if (!points.empty()) {
            std::memcpy(record_at<Point>(Table::points, first), points.data(), points.size_bytes());
        }
    }

    void build_d(const std::uint32_t node, PathEntry& entry) noexcept;
    void build_rect(const std::uint32_t node, PathEntry& entry, float width, float height) noexcept;
    void build_ellipse(const std::uint32_t node, const Tag tag, PathEntry& entry, float width, float height) noexcept;
    void build_line(const std::uint32_t node, PathEntry& entry, float width, float height) noexcept;
    void build_poly(const std::uint32_t node, bool closed, PathEntry& entry) noexcept;

    // The shape's path (built on its first use).
    const PathEntry* path_for(const std::uint32_t node, const Tag tag, const float width, const float height) noexcept {
        PathEntry* const entry = path_entry(node);
        if (entry == nullptr) return nullptr;
        if (!(*entry).done) {
            (*entry).done = true;
            switch (tag) {
            case Tag::path: build_d(node, *entry); break;
            case Tag::rect: build_rect(node, *entry, width, height); break;
            case Tag::circle:
            case Tag::ellipse: build_ellipse(node, tag, *entry, width, height); break;
            case Tag::line: build_line(node, *entry, width, height); break;
            case Tag::polyline: build_poly(node, false, *entry); break;
            case Tag::polygon: build_poly(node, true, *entry); break;
            default: break;
            }
        }
        if ((*entry).path == no_index) return nullptr;
        return entry;
    }

    void resolve_gradient(GradientEntry& entry, float width, float height) noexcept;
    bool paint_for(const PaintSpec& spec, const Style& style, const Box& box, float width, float height,
                   std::uint32_t& paint) noexcept;
    std::uint32_t clip_for(std::string_view id, const Map& map, const Box& box, bool box_allowed, std::uint32_t level,
                           float width, float height) noexcept;
    std::uint32_t stroke_for(const Style& style, float width, float height) noexcept;

    // A draw, into the mask draws table while a mask's content is written.
    std::uint32_t append_draw(const Draw& draw) noexcept {
        const Table table = mask_depth_ > 0U ? Table::mask_draws : Table::draws;
        const std::uint32_t at = append(table, draw);
        return at;
    }

    bool open_group(const float opacity, const std::uint32_t clip, const std::uint32_t label,
                    const std::uint32_t mask) noexcept {
        if (group_depth_ >= limits_.group_depth) {
            fail(ReadError::depth_exceeded);
            return false;
        }
        Draw draw{};
        draw.kind = DrawKind::begin_group;
        draw.opacity = opacity;
        draw.clip = clip;
        draw.label = label;
        draw.mask = mask;
        if (clip != no_index) draw.box = clip_box(clip);
        if (append_draw(draw) == no_index) return false;
        ++group_depth_;
        return true;
    }

    void close_group() noexcept {
        Draw draw{};
        draw.kind = DrawKind::end_group;
        (void)append_draw(draw);
        if (group_depth_ > 0U) --group_depth_;
    }

    // A length in bounding-box units: a number or a percentage of the box.
    float fraction(const std::uint32_t node, const std::string_view name, const float fallback) noexcept {
        bool found = false;
        const std::string_view text = nodes_.attribute(node, name, found);
        if (!found) return fallback;
        Length value{};
        if (!parse_length(text, value) || (value.unit != Unit::number && value.unit != Unit::percent)) {
            skip(Skipped::invalid_value);
            return fallback;
        }
        const double scaled = value.unit == Unit::percent ? value.value / 100.0 : value.value;
        return static_cast<float>(scaled);
    }

    PendingMask mask_for(std::string_view id, const Map& map, const Box& box, bool box_known, float width,
                         float height) noexcept;
    bool begin_mask_content(const PendingMask& mask, const WalkFrame& parent) noexcept;
    void end_mask_content(const WalkFrame& frame) noexcept;

    Box clip_box(const std::uint32_t clip) noexcept {
        if (counting_ || clip == no_index) return Box{};
        const Box box = (*record_at<Clip>(Table::clips, clip)).box;
        return box;
    }

    WalkFrame* push_frame() noexcept {
        if (top_ >= tables_.frames.slots.size()) {
            fail(ReadError::depth_exceeded);
            return nullptr;
        }
        WalkFrame* const frame = new (&tables_.frames.slots[top_].frame) WalkFrame{};
        ++top_;
        return frame;
    }

    bool open_container(const std::uint32_t node, const Style& style, const Map& map, const float width,
                        const float height, const std::uint32_t first_child, WalkFrame& frame) noexcept;
    void visit(std::uint32_t node) noexcept;
    void visit_use(std::uint32_t node, const Style& style, const Map& map) noexcept;
    void visit_viewport(std::uint32_t node, Tag tag, const Style& style, const Map& map) noexcept;
    // Text (the definitions after visit_viewport).
    enum class Places : std::uint8_t {
        none = 0,
        placed = 1,
        refused = 2,
    };
    void open_text(std::uint32_t node, TextKind kind, const WalkFrame& parent, WalkFrame& frame) noexcept;
    std::string_view collapsed(std::string_view raw, bool preserve) noexcept;
    Places resolve_places(std::uint32_t count, std::uint32_t& reach) noexcept;
    bool place_list(WalkFrame& holder, std::size_t key, std::uint32_t count) noexcept;
    void run_positions(std::uint32_t first, std::uint32_t end, bool keep_first, TextStyle& text) noexcept;
    bool path_style(std::uint32_t path_node, const WalkFrame& frame, TextStyle& text) noexcept;
    void text_node(std::uint32_t node, const WalkFrame& frame) noexcept;
    void line_run(std::string_view value, const WalkFrame& frame, std::uint32_t first, std::uint32_t end,
                  std::uint32_t reach) noexcept;
    void record_length(float advance, std::uint32_t first, std::uint32_t end) noexcept;
    void area_run(std::string_view value, const WalkFrame& frame) noexcept;
    void area_segment(std::string_view piece, const WalkFrame& frame, std::uint8_t flags) noexcept;
    void area_break(const WalkFrame& parent) noexcept;
    void finish_area(const WalkFrame& area) noexcept;
    void close_text(const WalkFrame& frame) noexcept;
    void begin_chunk(const WalkFrame& frame) noexcept;
    void open_paragraph() noexcept;
    void finish_chunk() noexcept;
    void push_embedding(const WalkFrame& frame, bool opening) noexcept;
    void append_paragraph(std::string_view text) noexcept;
    void collect_part(std::uint32_t part, std::string_view value, std::uint32_t characters) noexcept;
    void split_parts() noexcept;
    void visual_order(std::size_t count, float start) noexcept;
    void line_piece(std::string_view value, const WalkFrame& frame, std::uint32_t first, std::uint32_t reach,
                    Piece& piece, float head, bool ordered) noexcept;
    [[nodiscard]] float chunk_start(bool vertical) const noexcept;
    void end_text_path(const WalkFrame& frame) noexcept;
    bool shape_run(std::string_view value, const TextStyle& text, TextOutline& outline) noexcept;
    void draw_run(const WalkFrame& frame, const TextOutline& outline, const Map& map, std::string_view value,
                  const TextStyle& text) noexcept;
    [[nodiscard]] std::uint32_t font_for(const TextStyle& text) const noexcept;
    [[nodiscard]] std::uint32_t svg_glyph(const SvgFont& font, std::string_view value, std::size_t at,
                                          const TextStyle& text, std::size_t& used) const noexcept;
    [[nodiscard]] bool kern_names_right(const SvgFont& font, std::uint32_t kern, const SvgGlyph& glyph) const noexcept;
    [[nodiscard]] float svg_kerning(const SvgFont& font, std::uint32_t left, std::uint32_t right,
                                    bool vertical) const noexcept;
    bool svg_font_run(std::string_view value, const TextStyle& text, TextOutline& outline, const WalkFrame* frame,
                      const Map& map, float total) noexcept;
    void join_context(Part& part, std::string_view paragraph) const noexcept;
    void set_join(std::string_view text, std::uint32_t part) noexcept;
    bool path_point(const TextStyle& text, double distance, Point& point, Point& tangent,
                    double& length) noexcept;
    void draw_svg_glyph(const WalkFrame& frame, const SvgGlyph& glyph, const GlyphPlace& place,
                        const Map& map) noexcept;
    [[nodiscard]] Style text_paint(const WalkFrame& frame) const noexcept;
    [[nodiscard]] TextStyle run_style(const WalkFrame& frame) const noexcept;
    [[nodiscard]] const WalkFrame* text_holder(bool area) const noexcept;
    void draw_outline(const WalkFrame& frame, const TextOutline& outline, const Map& map) noexcept;
    void draw_shape(std::uint32_t node, Tag tag, const Style& style, const Map& map,
                    const PathEntry* text_path = nullptr) noexcept;
    bool read_root() noexcept;

    Nodes nodes_;
    ReaderTables& tables_;
    const Limits& limits_;
    bool counting_;
    std::span<std::byte> block_;
    Counts capacity_;
    Counts counts_{};
    std::array<std::uint64_t, table_count> table_limits_{};
    std::array<std::size_t, table_count> offsets_{};
    Diagnostics diagnostics_{};
    stx_svg::Frame frame_{};
    ReadError error_{ReadError::none};
    std::size_t top_{0U};
    std::uint32_t visits_{0U};
    std::uint32_t group_depth_{0U};
    // Open mask_content frames: draws go to the mask draws table.
    std::uint32_t mask_depth_{0U};
    std::array<SlotKey, slot_ceiling> slot_keys_{};
    std::size_t slot_count_{0U};
    Map last_map_{};
    std::uint32_t last_map_index_{no_index};
    bool have_last_map_{false};
    ReadOptions options_{};
    std::uint32_t selected_{no_index};
    Pass pass_{Pass::count};
    // Text: the bytes outlined (a use chain must not shape unbounded
    // copies); the chunks begun, the current one and its anchor, and
    // whether the next character begins one; the pen; the characters of
    // the open text element so far; whether one of them was not white
    // space, and a space waits for the next (xml:space="default"); the
    // textLength records and textArea segments begun.
    std::size_t text_bytes_{};
    std::size_t chunks_{};
    std::size_t current_chunk_{};
    float anchor_{};
    bool chunk_due_{};
    Point pen_{};
    std::uint32_t characters_{};
    bool preceding_{};
    bool space_{};
    std::size_t lengths_{};
    std::size_t segments_{};
    // Bidi and lines: the runs and pieces begun; the open paragraph (a
    // chunk or a textArea): whether one is open, its first run, its origin,
    // its base direction and the bytes of its text; the open text
    // element's direction and writing mode.
    std::size_t parts_{};
    std::size_t pieces_{};
    bool chunk_open_{};
    std::size_t chunk_first_part_{};
    Point chunk_origin_{};
    bool chunk_rtl_{};
    std::size_t bidi_used_{};
    bool text_rtl_{};
    bool text_vertical_{};
    // The SVG font of the run being placed (no_index for the provider's),
    // and its decoration lines.
    std::uint32_t run_font_{no_index};
    std::array<Box, 3> font_lines_{};
    // The run an SVG font run's characters join within: its text, the
    // shaped piece's byte in it, and the joining outside it (Part).
    std::string_view join_text_{};
    std::size_t join_offset_{0U};
    std::uint8_t join_before_{0U};
    std::uint8_t join_after_{0U};
};

Box box_of(const std::span<const Point> points) noexcept {
    Box box{};
    for (const Point& point : points) {
        if (box.left > box.right) {
            box = Box{point.x, point.y, point.x, point.y};
            continue;
        }
        if (point.x < box.left) box.left = point.x;
        if (point.y < box.top) box.top = point.y;
        if (point.x > box.right) box.right = point.x;
        if (point.y > box.bottom) box.bottom = point.y;
    }
    return box;
}

void Walker::build_d(const std::uint32_t node, PathEntry& entry) noexcept {
    const std::string_view text = nodes_.attribute(node, "d");
    const stxlib::View<char> view(text.data(), text.size());
    // The census sized both arrays for the largest path in this file.
    // Decode straight into that storage and consume only the valid prefix.
    const stxlib::MutableView<stxlib::path_data::Verb> verbs(tables_.scratch_verbs.data(), tables_.scratch_verbs.size());
    const stxlib::MutableView<stxlib::path_data::Point> points(tables_.scratch_points.data(), tables_.scratch_points.size());
    const stxlib::path_data::Result read = stxlib::path_data::read(view, verbs, points);
    if (read.problem == stxlib::path_data::Problem::storage_exceeded) {
        fail(ReadError::internal);
        return;
    }
    if (!read.succeeded() && !text.empty()) { skip(Skipped::invalid_path); }
    if (read.verb_count < 2U) { return; }
    const std::uint32_t verb_count = static_cast<std::uint32_t>(read.verb_count);
    const std::uint32_t point_count = static_cast<std::uint32_t>(read.point_count);
    // Every point as a float before anything is reserved: a path with a
    // point beyond float's range is skipped as invalid.
    for (std::uint32_t index = 0U; index < point_count; ++index) {
        const stxlib::path_data::Point& source = tables_.scratch_points[index];
        float x = 0.0F;
        float y = 0.0F;
        if (!narrowed(source.x, x) || !narrowed(source.y, y)) {
            skip(Skipped::invalid_path);
            return;
        }
    }
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(verb_count, point_count, first_verb, first_point) == no_index) { return; }
    Box box{};
    for (std::uint32_t index = 0U; index < point_count; ++index) {
        const stxlib::path_data::Point& source = tables_.scratch_points[index];
        const Point point{static_cast<float>(source.x), static_cast<float>(source.y)};
        box = union_box(box, Box{point.x, point.y, point.x, point.y});
        if (!counting_) *record_at<Point>(Table::points, first_point + index) = point;
    }
    if (!counting_) {
        for (std::uint32_t index = 0U; index < verb_count; ++index) {
            *record_at<Verb>(Table::verbs, first_verb + index) = static_cast<Verb>(tables_.scratch_verbs[index]);
        }
    }
    finish_path(entry, first_verb, verb_count, first_point, point_count, box);
}

void Walker::build_rect(const std::uint32_t node, PathEntry& entry, const float width, const float height) noexcept {
    const float x = length(node, "x", Axis::x, 0.0F, width, height);
    const float y = length(node, "y", Axis::y, 0.0F, width, height);
    const float w = length(node, "width", Axis::x, 0.0F, width, height);
    const float h = length(node, "height", Axis::y, 0.0F, width, height);
    if (!(w > 0.0F) || !(h > 0.0F)) return;
    bool has_rx = false;
    bool has_ry = false;
    (void)nodes_.attribute(node, "rx", has_rx);
    (void)nodes_.attribute(node, "ry", has_ry);
    float rx = length(node, "rx", Axis::x, 0.0F, width, height);
    float ry = length(node, "ry", Axis::y, 0.0F, width, height);
    // SVG 1.1 9.2: a missing radius takes the other's; both clamp to half
    // the side.
    if (!has_rx) rx = ry;
    if (!has_ry) ry = rx;
    if (rx < 0.0F) rx = 0.0F;
    if (ry < 0.0F) ry = 0.0F;
    if (rx > w / 2.0F) rx = w / 2.0F;
    if (ry > h / 2.0F) ry = h / 2.0F;
    const bool rounded = rx > 0.0F && ry > 0.0F;
    const std::uint32_t verb_count = rounded ? 10U : 5U;
    const std::uint32_t point_count = rounded ? 17U : 4U;
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(verb_count, point_count, first_verb, first_point) == no_index) return;
    const Box box{x, y, x + w, y + h};
    if (!rounded) {
        const std::array<Verb, 5> verbs{Verb::move, Verb::line, Verb::line, Verb::line, Verb::close};
        const std::array<Point, 4> points{Point{x, y}, Point{x + w, y}, Point{x + w, y + h}, Point{x, y + h}};
        put_verbs(first_verb, verbs);
        put_points(first_point, points);
    } else {
        constexpr float kappa = 0.5522847498307936F;
        const float kx = rx * kappa;
        const float ky = ry * kappa;
        const float right = x + w;
        const float bottom = y + h;
        const std::array<Verb, 10> verbs{Verb::move, Verb::line, Verb::cubic, Verb::line, Verb::cubic,
                                         Verb::line, Verb::cubic, Verb::line, Verb::cubic, Verb::close};
        const std::array<Point, 17> points{
            Point{x + rx, y},           Point{right - rx, y},          Point{right - rx + kx, y},
            Point{right, y + ry - ky},  Point{right, y + ry},          Point{right, bottom - ry},
            Point{right, bottom - ry + ky}, Point{right - rx + kx, bottom}, Point{right - rx, bottom},
            Point{x + rx, bottom},      Point{x + rx - kx, bottom},    Point{x, bottom - ry + ky},
            Point{x, bottom - ry},      Point{x, y + ry},              Point{x, y + ry - ky},
            Point{x + rx - kx, y},      Point{x + rx, y}};
        put_verbs(first_verb, verbs);
        put_points(first_point, points);
    }
    finish_path(entry, first_verb, verb_count, first_point, point_count, box);
}

void Walker::build_ellipse(const std::uint32_t node, const Tag tag, PathEntry& entry, const float width,
                           const float height) noexcept {
    const float cx = length(node, "cx", Axis::x, 0.0F, width, height);
    const float cy = length(node, "cy", Axis::y, 0.0F, width, height);
    float rx = 0.0F;
    float ry = 0.0F;
    if (tag == Tag::circle) {
        rx = length(node, "r", Axis::diagonal, 0.0F, width, height);
        ry = rx;
    } else {
        rx = length(node, "rx", Axis::x, 0.0F, width, height);
        ry = length(node, "ry", Axis::y, 0.0F, width, height);
    }
    if (!(rx > 0.0F) || !(ry > 0.0F)) return;
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(6U, 13U, first_verb, first_point) == no_index) return;
    constexpr float kappa = 0.5522847498307936F;
    const float kx = rx * kappa;
    const float ky = ry * kappa;
    const std::array<Verb, 6> verbs{Verb::move, Verb::cubic, Verb::cubic, Verb::cubic, Verb::cubic, Verb::close};
    const std::array<Point, 13> points{
        Point{cx + rx, cy},      Point{cx + rx, cy + ky}, Point{cx + kx, cy + ry}, Point{cx, cy + ry},
        Point{cx - kx, cy + ry}, Point{cx - rx, cy + ky}, Point{cx - rx, cy},      Point{cx - rx, cy - ky},
        Point{cx - kx, cy - ry}, Point{cx, cy - ry},      Point{cx + kx, cy - ry}, Point{cx + rx, cy - ky},
        Point{cx + rx, cy}};
    put_verbs(first_verb, verbs);
    put_points(first_point, points);
    finish_path(entry, first_verb, 6U, first_point, 13U, Box{cx - rx, cy - ry, cx + rx, cy + ry});
}

void Walker::build_line(const std::uint32_t node, PathEntry& entry, const float width, const float height) noexcept {
    const Point start{length(node, "x1", Axis::x, 0.0F, width, height), length(node, "y1", Axis::y, 0.0F, width, height)};
    const Point end{length(node, "x2", Axis::x, 0.0F, width, height), length(node, "y2", Axis::y, 0.0F, width, height)};
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(2U, 2U, first_verb, first_point) == no_index) return;
    const std::array<Verb, 2> verbs{Verb::move, Verb::line};
    const std::array<Point, 2> points{start, end};
    put_verbs(first_verb, verbs);
    put_points(first_point, points);
    finish_path(entry, first_verb, 2U, first_point, 2U, box_of(points));
}

void Walker::build_poly(const std::uint32_t node, const bool closed, PathEntry& entry) noexcept {
    const std::string_view text = nodes_.attribute(node, "points");
    // Pairs up to the first error or an odd last number (SVG 1.1 F.2).
    std::size_t at = 0U;
    // A pair beyond float's range is an error there too.
    std::uint32_t pairs = 0U;
    bool out_of_range = false;
    while (true) {
        double x = 0.0;
        double y = 0.0;
        if (!read_number(text, at, x) || !read_number(text, at, y)) break;
        float narrow_x = 0.0F;
        float narrow_y = 0.0F;
        if (!narrowed(x, narrow_x) || !narrowed(y, narrow_y)) {
            out_of_range = true;
            break;
        }
        ++pairs;
    }
    if (out_of_range || trimmed(text.substr(at)).size() != 0U) skip(Skipped::invalid_path);
    if (pairs < 2U) return;
    const std::uint32_t verb_count = pairs + (closed ? 1U : 0U);
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(verb_count, pairs, first_verb, first_point) == no_index) return;
    Box box{};
    at = 0U;
    for (std::uint32_t index = 0U; index < pairs; ++index) {
        double x = 0.0;
        double y = 0.0;
        (void)read_number(text, at, x);
        (void)read_number(text, at, y);
        const Point point{static_cast<float>(x), static_cast<float>(y)};
        box = union_box(box, Box{point.x, point.y, point.x, point.y});
        if (counting_) continue;
        *record_at<Point>(Table::points, first_point + index) = point;
        *record_at<Verb>(Table::verbs, first_verb + index) = index == 0U ? Verb::move : Verb::line;
    }
    if (closed && !counting_) *record_at<Verb>(Table::verbs, first_verb + pairs) = Verb::close;
    finish_path(entry, first_verb, verb_count, first_point, pairs, box);
}

void Walker::resolve_gradient(GradientEntry& entry, const float width, const float height) noexcept {
    entry.state = GradientState::none;
    const Tag kind = tables_.tags[entry.node];
    // The attributes along the href chain: the first that gives each wins.
    constexpr std::size_t attribute_total = 13U;
    constexpr std::array<std::string_view, attribute_total> names{
        "x1", "y1", "x2", "y2", "cx", "cy", "r", "fx", "fy", "fr", "gradientUnits", "gradientTransform", "spreadMethod"};
    std::array<std::string_view, attribute_total> values{};
    std::array<bool, attribute_total> found{};
    std::uint32_t stops_node = 0U;
    bool have_stops = false;
    std::uint32_t current = entry.node;
    for (std::uint32_t hop = 0U; hop < 16U && current != no_index; ++hop) {
        for (std::size_t index = 0U; index < attribute_total; ++index) {
            if (found[index]) continue;
            values[index] = nodes_.attribute(current, names[index], found[index]);
        }
        if (!have_stops) {
            for (std::uint32_t child = nodes_.first_child(current); child != 0U; child = nodes_.next_sibling(child)) {
                if (nodes_.element(child) && tables_.tags[child] == Tag::stop) {
                    have_stops = true;
                    stops_node = current;
                    break;
                }
            }
        }
        std::string_view id{};
        if (!parse_href(nodes_.href(current), id)) break;
        const std::uint32_t next = find_id(id);
        if (next == no_index || next == current || !is_gradient(tables_.tags[next])) break;
        current = next;
    }
    entry.bounding_box_units = !(found[10] && trimmed(values[10]) == "userSpaceOnUse");
    if (found[11] && !parse_transform(values[11], entry.transform)) skip(Skipped::invalid_value);
    Spread spread = Spread::pad;
    if (found[12] && trimmed(values[12]) == "reflect") spread = Spread::reflect;
    if (found[12] && trimmed(values[12]) == "repeat") spread = Spread::repeat;
    // A coordinate: a fraction of the box in bounding-box units, a length
    // of the viewport in user space.
    std::array<float, 10> numbers{0.0F, 0.0F, 1.0F, 0.0F, 0.5F, 0.5F, 0.5F, 0.5F, 0.5F, 0.0F};
    constexpr std::array<Axis, 10> axes{Axis::x, Axis::y, Axis::x, Axis::y, Axis::x,
                                        Axis::y, Axis::diagonal, Axis::x, Axis::y, Axis::diagonal};
    for (std::size_t index = 0U; index < numbers.size(); ++index) {
        if (!entry.bounding_box_units) {
            const Length fallback{numbers[index] * 100.0, Unit::percent};
            numbers[index] = resolved(fallback, axes[index], width, height);
        }
        if (!found[index]) continue;
        Length value{};
        if (!parse_length(values[index], value)) {
            skip(Skipped::invalid_value);
            continue;
        }
        if (entry.bounding_box_units) {
            numbers[index] = static_cast<float>(value.unit == Unit::percent ? value.value / 100.0 : value.value);
        } else {
            numbers[index] = resolved(value, axes[index], width, height);
        }
    }
    // The focus defaults to the centre.
    if (!found[7]) numbers[7] = numbers[4];
    if (!found[8]) numbers[8] = numbers[5];
    if (!have_stops) return;
    // The stops, cascaded from the element that holds them.
    Style holder{};
    compute_style(stops_node, Style{}, holder);
    std::array<Colour, maximum_stops> colours{};
    std::uint32_t stop_total = 0U;
    bool slotted = false;
    bool dropped = false;
    float previous = 0.0F;
    std::uint32_t last_slot = no_index;
    const std::uint32_t first_stop = counts_.of(Table::stops);
    for (std::uint32_t child = nodes_.first_child(stops_node); child != 0U; child = nodes_.next_sibling(child)) {
        if (!nodes_.element(child) || tables_.tags[child] != Tag::stop) continue;
        if (stop_total >= maximum_stops) {
            dropped = true;
            continue;
        }
        Style style{};
        compute_style(child, holder, style);
        double offset = 0.0;
        bool has_offset = false;
        const std::string_view text = nodes_.attribute(child, "offset", has_offset);
        if (has_offset && !parse_fraction(text, offset)) skip(Skipped::invalid_value);
        float clamped = static_cast<float>(offset < 0.0 ? 0.0 : (offset > 1.0 ? 1.0 : offset));
        if (clamped < previous) clamped = previous;
        previous = clamped;
        Stop stop{};
        stop.offset = clamped;
        stop.opacity = style.own.stop_opacity;
        Colour colour{};
        std::uint32_t slot = no_index;
        colour_or_slot(style.own.stop_color, style.in.color, colour, slot);
        colour.alpha = static_cast<std::uint8_t>(std::lround(static_cast<float>(colour.alpha) * stop.opacity));
        stop.colour = colour;
        stop.slot = slot;
        slotted = slotted || slot != no_index;
        last_slot = slot;
        colours[stop_total] = colour;
        if (append(Table::stops, stop) == no_index) return;
        ++stop_total;
    }
    if (dropped) skip(Skipped::stops_dropped);
    if (stop_total == 0U) return;
    const Colour last = colours[stop_total - 1U];
    // A zero-length vector or radius paints the last stop (SVG 1.1 13.2).
    const bool degenerate = kind == Tag::linear_gradient ? (numbers[0] == numbers[2] && numbers[1] == numbers[3])
                                                         : !(numbers[6] > 0.0F);
    if (degenerate) {
        entry.state = GradientState::last_stop;
        entry.last_colour = last;
        entry.last_slot = last_slot;
        return;
    }
    Gradient gradient{};
    gradient.kind = kind == Tag::linear_gradient ? GradientKind::linear : GradientKind::radial;
    gradient.spread = spread;
    const std::string_view interpolation = nodes_.attribute(entry.node, "color-interpolation");
    gradient.interpolation = trimmed(interpolation) == "linearRGB" ? Interpolation::linear_rgb : Interpolation::srgb;
    gradient.x1 = numbers[0];
    gradient.y1 = numbers[1];
    gradient.x2 = numbers[2];
    gradient.y2 = numbers[3];
    gradient.cx = numbers[4];
    gradient.cy = numbers[5];
    gradient.r = numbers[6];
    gradient.fx = numbers[7];
    gradient.fy = numbers[8];
    gradient.fr = numbers[9];
    gradient.first_stop = first_stop;
    gradient.stop_count = stop_total;
    if (!slotted) {
        const std::uint32_t sample_count = static_cast<std::uint32_t>(ramp_sample_count(stop_total));
        const std::uint32_t first_sample = reserve(Table::samples, sample_count);
        if (first_sample == no_index) return;
        gradient.first_sample = first_sample;
        gradient.sample_count = sample_count;
        if (!counting_) {
            const std::span<std::uint32_t> samples(record_at<std::uint32_t>(Table::samples, first_sample), sample_count);
            if (!sample_ramp(std::span<const Colour>(colours.data(), stop_total), gradient.interpolation, samples)) {
                fail(ReadError::internal);
                return;
            }
        }
    }
    entry.gradient = append(Table::gradients, gradient);
    if (entry.gradient != no_index) entry.state = GradientState::gradient;
}

bool Walker::paint_for(const PaintSpec& spec, const Style& style, const Box& box, const float width,
                       const float height, std::uint32_t& paint_index) noexcept {
    Paint paint{};
    PaintSpec chosen = spec;
    if (spec.kind == PaintSpecKind::url) {
        const std::uint32_t target = find_id(spec.reference);
        const Tag tag = target == no_index ? Tag::unknown : tables_.tags[target];
        if (is_gradient(tag)) {
            GradientEntry* const found = gradient_entry(target);
            if (found == nullptr) return false;
            GradientEntry& gradient = *found;
            if (gradient.state == GradientState::unresolved) resolve_gradient(gradient, width, height);
            if (error_ != ReadError::none || gradient.state == GradientState::none) return false;
            if (gradient.state == GradientState::last_stop) {
                paint.kind = gradient.last_slot != no_index ? PaintKind::slot : PaintKind::solid;
                paint.colour = gradient.last_colour;
                paint.slot = gradient.last_slot;
            } else {
                Map map = gradient.transform;
                if (gradient.bounding_box_units) {
                    const float box_width = box.right - box.left;
                    const float box_height = box.bottom - box.top;
                    // A gradient over a box with no area paints nothing.
                    if (!(box_width > 0.0F) || !(box_height > 0.0F)) return false;
                    const Map unit{box_width, 0.0F, 0.0F, box_height, box.left, box.top};
                    map = multiply(unit, gradient.transform);
                }
                paint.kind = PaintKind::gradient;
                paint.gradient = gradient.gradient;
                paint.map = map;
            }
            paint_index = append(Table::paints, paint);
            return paint_index != no_index;
        }
        if (tag == Tag::solid_color) {
            Style solid{};
            compute_style(target, Style{}, solid);
            Colour colour{};
            std::uint32_t slot = no_index;
            colour_or_slot(solid.own.solid_color, style.in.color, colour, slot);
            colour.alpha = static_cast<std::uint8_t>(std::lround(static_cast<float>(colour.alpha) *
                                                                 solid.own.solid_opacity));
            paint.kind = slot != no_index ? PaintKind::slot : PaintKind::solid;
            paint.colour = colour;
            paint.slot = slot;
            paint_index = append(Table::paints, paint);
            return paint_index != no_index;
        }
        skip(tag == Tag::pattern ? Skipped::pattern : Skipped::invalid_reference);
        // The fallback, or nothing.
        chosen.kind = spec.fallback_kind;
        chosen.colour = spec.fallback;
    }
    switch (chosen.kind) {
    case PaintSpecKind::none: return false;
    case PaintSpecKind::colour:
        paint.kind = PaintKind::solid;
        paint.colour = chosen.colour;
        break;
    case PaintSpecKind::current_colour:
        paint.kind = PaintKind::slot;
        paint.colour = style.in.color;
        paint.slot = slot_index("currentColor", style.in.color, true);
        break;
    case PaintSpecKind::variable:
        paint.kind = PaintKind::slot;
        paint.colour = fallback_colour(chosen, style.in.color);
        paint.slot = slot_index(chosen.reference, paint.colour, false);
        break;
    default: return false;
    }
    if (error_ != ReadError::none) return false;
    if (paint.kind == PaintKind::solid && paint.colour.alpha == 0U) return false;
    paint_index = append(Table::paints, paint);
    return paint_index != no_index;
}

std::uint32_t Walker::stroke_for(const Style& style, const float width, const float height) noexcept {
    Stroke stroke{};
    stroke.width = resolved(style.in.stroke_width, Axis::diagonal, width, height);
    stroke.miter_limit = style.in.miter_limit;
    stroke.cap = style.in.cap;
    stroke.join = style.in.join;
    stroke.non_scaling = style.own.non_scaling ? 1U : 0U;
    if (style.in.dash_overflow) skip(Skipped::dashes_dropped);
    stroke.dash_count = style.in.dash_count;
    for (std::size_t index = 0U; index < style.in.dash_count; ++index) {
        stroke.dashes[index] = resolved(style.in.dashes[index], Axis::diagonal, width, height);
    }
    stroke.dash_offset = resolved(style.in.dash_offset, Axis::diagonal, width, height);
    const std::uint32_t index = append(Table::strokes, stroke);
    return index;
}

std::uint32_t Walker::clip_for(const std::string_view id, const Map& map, const Box& box, const bool box_allowed,
                               const std::uint32_t level, const float width, const float height) noexcept {
    const std::uint32_t target = find_id(id);
    if (target == no_index || tables_.tags[target] != Tag::clip_path) {
        skip(Skipped::invalid_reference);
        return no_index;
    }
    if (level > 1U) {
        skip(Skipped::unsupported_clip);
        return no_index;
    }
    const bool box_units = trimmed(nodes_.attribute(target, "clipPathUnits")) == "objectBoundingBox";
    if (box_units && !box_allowed) {
        skip(Skipped::unsupported_clip);
        return no_index;
    }
    Map clip_map = multiply(map, transform_of(target, "transform"));
    if (box_units) {
        const Map unit{box.right - box.left, 0.0F, 0.0F, box.bottom - box.top, box.left, box.top};
        clip_map = multiply(clip_map, unit);
    }
    Style clip_style{};
    compute_style(target, Style{}, clip_style);
    std::uint32_t parent = no_index;
    if (!clip_style.own.clip_path.empty()) {
        parent = clip_for(clip_style.own.clip_path, map, box, box_allowed, level + 1U, width, height);
    }
    const std::uint32_t first_shape = counts_.of(Table::clip_shapes);
    std::uint32_t shape_count = 0U;
    Box clip_box_total{};
    const bool empty_box = box_units && (!(box.right > box.left) || !(box.bottom > box.top));
    for (std::uint32_t child = nodes_.first_child(target); child != 0U && !empty_box; child = nodes_.next_sibling(child)) {
        if (!nodes_.element(child) || error_ != ReadError::none) continue;
        ++visits_;
        if (visits_ > limits_.visits) {
            fail(ReadError::visits_exceeded);
            return no_index;
        }
        std::uint32_t shape = child;
        Tag tag = tables_.tags[child];
        Map shape_map = multiply(clip_map, transform_of(child, "transform"));
        Style shape_style{};
        compute_style(child, clip_style, shape_style);
        if (tag == Tag::use) {
            std::string_view reference{};
            const std::uint32_t used = parse_href(nodes_.href(child), reference) ? find_id(reference) : no_index;
            if (used == no_index || !is_shape(tables_.tags[used])) {
                skip(Skipped::invalid_reference);
                continue;
            }
            const float x = length(child, "x", Axis::x, 0.0F, width, height);
            const float y = length(child, "y", Axis::y, 0.0F, width, height);
            shape_map = multiply(multiply(shape_map, translation(x, y)), transform_of(used, "transform"));
            const Style use_style = shape_style;
            compute_style(used, use_style, shape_style);
            shape = used;
            tag = tables_.tags[used];
        }
        if (tag == Tag::text) {
            skip(Skipped::text);
            continue;
        }
        if (!is_shape(tag) || !shape_style.own.displayed || !shape_style.in.visible) continue;
        if (!shape_style.own.clip_path.empty()) skip(Skipped::unsupported_clip);
        const PathEntry* const path = path_for(shape, tag, width, height);
        if (path == nullptr) continue;
        ClipShape clip_shape{};
        clip_shape.path = (*path).path;
        clip_shape.map = map_index(shape_map);
        clip_shape.rule = shape_style.in.clip_rule;
        // Clip shapes are a contiguous run: a path or map written above lies
        // in its own table.
        if (append(Table::clip_shapes, clip_shape) == no_index) return no_index;
        clip_box_total = union_box(clip_box_total, apply(shape_map, (*path).box));
        ++shape_count;
    }
    if (error_ != ReadError::none) return no_index;
    if (counts_.of(Table::clip_shapes) != first_shape + shape_count) {
        fail(ReadError::internal);
        return no_index;
    }
    Clip clip{};
    clip.first_shape = first_shape;
    clip.shape_count = shape_count;
    clip.parent = parent;
    clip.box = clip_box_total;
    const std::uint32_t index = append(Table::clips, clip);
    return index;
}

// The mask `id` names for an element drawn through `map` whose box (in its
// own coordinates) is `box` when `box_known`: its record written, the
// content still to come (begin_mask_content, after the element). No
// record (and the element drawn unmasked) for a reference to no mask, a
// mask inside its own content, nesting past maximum_mask_nesting, or
// bounding-box content units with no box known.
PendingMask Walker::mask_for(const std::string_view id, const Map& map, const Box& box, const bool box_known,
                             const float width, const float height) noexcept {
    PendingMask pending{};
    const std::uint32_t target = find_id(id);
    if (target == no_index || tables_.tags[target] != Tag::mask) {
        skip(Skipped::invalid_reference);
        return pending;
    }
    for (std::size_t index = 0U; index < top_; ++index) {
        const WalkFrame& open = tables_.frames[index];
        if (open.kind == FrameKind::mask_content && open.mask.node == target) {
            skip(Skipped::mask);
            return pending;
        }
    }
    if (mask_depth_ >= maximum_mask_nesting) {
        skip(Skipped::mask);
        return pending;
    }
    const float box_width = box.right - box.left;
    const float box_height = box.bottom - box.top;
    const bool content_in_box = trimmed(nodes_.attribute(target, "maskContentUnits")) == "objectBoundingBox";
    if (content_in_box && !box_known) {
        skip(Skipped::mask);
        return pending;
    }
    Mask record{};
    record.mode = trimmed(nodes_.attribute(target, "mask-type")) == "alpha" ? MaskMode::alpha : MaskMode::luminance;
    // The region (SVG 1.1 14.4): maskUnits, objectBoundingBox by default,
    // -10% -10% 120% 120% of the box; in user space, of the viewport.
    const bool region_in_user_space = trimmed(nodes_.attribute(target, "maskUnits")) == "userSpaceOnUse";
    if (region_in_user_space) {
        const float x = length(target, "x", Axis::x, -0.1F * width, width, height);
        const float y = length(target, "y", Axis::y, -0.1F * height, width, height);
        const float region_width = length(target, "width", Axis::x, 1.2F * width, width, height);
        const float region_height = length(target, "height", Axis::y, 1.2F * height, width, height);
        record.region = Box{x, y, x + std::max(region_width, 0.0F), y + std::max(region_height, 0.0F)};
        record.has_region = 1U;
    } else if (box_known) {
        const float x = fraction(target, "x", -0.1F);
        const float y = fraction(target, "y", -0.1F);
        const float region_width = std::max(fraction(target, "width", 1.2F), 0.0F);
        const float region_height = std::max(fraction(target, "height", 1.2F), 0.0F);
        const bool empty = !(box_width > 0.0F) || !(box_height > 0.0F);
        record.region = empty ? Box{0.0F, 0.0F, 0.0F, 0.0F}
                              : Box{box.left + x * box_width, box.top + y * box_height,
                                    box.left + (x + region_width) * box_width,
                                    box.top + (y + region_height) * box_height};
        record.has_region = 1U;
    }
    if (record.has_region != 0U) {
        record.region_map = map_index(map);
        if (record.region_map == no_index) return pending;
    }
    pending.content_map = map;
    if (content_in_box) {
        const Map unit{box_width, 0.0F, 0.0F, box_height, box.left, box.top};
        pending.content_map = multiply(map, unit);
    }
    pending.record = append(Table::masks, record);
    pending.node = target;
    return pending;
}

// Opens a mask_content frame for `mask` above the frames: its begin_mask
// bracket, then its children are walked as any container's, into the mask
// draws table, with the style the mask element itself computes (its
// content inherits from the mask, not from the element masked).
bool Walker::begin_mask_content(const PendingMask& mask, const WalkFrame& parent) noexcept {
    if (mask.record == no_index) return true;
    const float width = parent.viewport_width;
    const float height = parent.viewport_height;
    const std::uint32_t use_depth = parent.use_depth;
    WalkFrame* const frame = push_frame();
    if (frame == nullptr) return false;
    ++mask_depth_;
    Draw bracket{};
    bracket.kind = DrawKind::begin_mask;
    bracket.mask = mask.record;
    if (append_draw(bracket) == no_index) {
        --mask_depth_;
        --top_;
        return false;
    }
    if (!counting_) (*record_at<Mask>(Table::masks, mask.record)).first_draw = counts_.of(Table::mask_draws);
    compute_style(mask.node, Style{}, (*frame).style);
    (*frame).node = mask.node;
    (*frame).next = nodes_.first_child(mask.node);
    (*frame).map = mask.content_map;
    (*frame).viewport_width = width;
    (*frame).viewport_height = height;
    (*frame).use_depth = use_depth;
    (*frame).kind = FrameKind::mask_content;
    (*frame).mask = mask;
    return true;
}

// Closes a mask_content frame: its end_mask bracket, and its record's run.
void Walker::end_mask_content(const WalkFrame& frame) noexcept {
    if (!counting_) {
        Mask& record = *record_at<Mask>(Table::masks, frame.mask.record);
        record.draw_count = counts_.of(Table::mask_draws) - record.first_draw;
    }
    Draw bracket{};
    bracket.kind = DrawKind::end_mask;
    (void)append_draw(bracket);
    if (mask_depth_ > 0U) --mask_depth_;
}

bool Walker::open_container(const std::uint32_t node, const Style& style, const Map& map, const float width,
                            const float height, const std::uint32_t first_child, WalkFrame& frame) noexcept {
    if (style.own.filtered) skip(Skipped::filter);
    if (style.own.blended) skip(Skipped::blend_mode);
    std::uint32_t clip = no_index;
    if (!style.own.clip_path.empty()) clip = clip_for(style.own.clip_path, map, Box{}, false, 0U, width, height);
    // A group's box is not known here: a mask in bounding-box content units
    // is refused, and one in bounding-box region units has no region.
    PendingMask mask{};
    if (!style.own.mask.empty()) mask = mask_for(style.own.mask, map, Box{}, false, width, height);
    if (error_ != ReadError::none) return false;
    const bool group = style.own.opacity < 1.0F || clip != no_index || mask.record != no_index;
    if (group && !open_group(style.own.opacity, clip, no_index, mask.record)) return false;
    frame.mask = mask;
    frame.node = node;
    frame.selected = selected_ == no_index || node == selected_ || mask_depth_ != 0U ||
                     (top_ > 1U && tables_.frames[top_ - 2U].selected);
    frame.next = first_child;
    frame.style = style;
    frame.map = map;
    frame.viewport_width = width;
    frame.viewport_height = height;
    frame.group_open = group;
    return true;
}

void Walker::visit_use(const std::uint32_t node, const Style& style, const Map& map) noexcept {
    const WalkFrame& parent = tables_.frames[top_ - 1U];
    std::string_view id{};
    const std::uint32_t target = parse_href(nodes_.href(node), id) ? find_id(id) : no_index;
    if (target == no_index) {
        skip(Skipped::invalid_reference);
        return;
    }
    if (parent.use_depth + 1U > limits_.use_depth) {
        fail(ReadError::use_depth_exceeded);
        return;
    }
    // A use inside what it uses, at any depth, is a cycle.
    for (std::size_t index = 0U; index < top_; ++index) {
        const WalkFrame& open = tables_.frames[index];
        if (open.node == target || open.use_target == target || target == node) {
            fail(ReadError::reference_cycle);
            return;
        }
    }
    const float x = length(node, "x", Axis::x, 0.0F, parent.viewport_width, parent.viewport_height);
    const float y = length(node, "y", Axis::y, 0.0F, parent.viewport_width, parent.viewport_height);
    const Map placed = multiply(map, translation(x, y));
    const float width = parent.viewport_width;
    const float height = parent.viewport_height;
    const std::uint32_t use_depth = parent.use_depth + 1U;
    WalkFrame* const frame = push_frame();
    if (frame == nullptr) return;
    if (!open_container(node, style, placed, width, height, target, *frame)) {
        --top_;
        return;
    }
    (*frame).kind = FrameKind::use;
    (*frame).single = true;
    (*frame).use_target = target;
    (*frame).use_depth = use_depth;
}

void Walker::visit_viewport(const std::uint32_t node, const Tag tag, const Style& style, const Map& map) noexcept {
    const WalkFrame& parent = tables_.frames[top_ - 1U];
    const float parent_width = parent.viewport_width;
    const float parent_height = parent.viewport_height;
    // A symbol or svg placed by a use takes the use's width and height.
    const std::uint32_t sizing = parent.kind == FrameKind::use ? parent.node : node;
    bool has_width = false;
    bool has_height = false;
    (void)nodes_.attribute(sizing, "width", has_width);
    (void)nodes_.attribute(sizing, "height", has_height);
    const std::uint32_t width_node = has_width ? sizing : node;
    const std::uint32_t height_node = has_height ? sizing : node;
    const float width = length(width_node, "width", Axis::x, parent_width, parent_width, parent_height);
    const float height = length(height_node, "height", Axis::y, parent_height, parent_width, parent_height);
    const float x = tag == Tag::svg ? length(node, "x", Axis::x, 0.0F, parent_width, parent_height) : 0.0F;
    const float y = tag == Tag::svg ? length(node, "y", Axis::y, 0.0F, parent_width, parent_height) : 0.0F;
    if (!(width > 0.0F) || !(height > 0.0F)) return;
    Box view_box{};
    Map placed = multiply(map, translation(x, y));
    float inner_width = width;
    float inner_height = height;
    bool has_view_box = false;
    const std::string_view view_box_text = nodes_.attribute(node, "viewBox", has_view_box);
    if (has_view_box && parse_view_box(view_box_text, view_box)) {
        Align align = Align::x_mid_y_mid;
        bool slice = false;
        bool has_aspect = false;
        const std::string_view aspect = nodes_.attribute(node, "preserveAspectRatio", has_aspect);
        if (has_aspect && !parse_aspect(aspect, align, slice)) skip(Skipped::invalid_value);
        placed = multiply(placed, viewport_map(view_box, align, slice, 0.0F, 0.0F, width, height));
        inner_width = view_box.right - view_box.left;
        inner_height = view_box.bottom - view_box.top;
    }
    WalkFrame* const frame = push_frame();
    if (frame == nullptr) return;
    if (!open_container(node, style, placed, inner_width, inner_height, nodes_.first_child(node), *frame)) {
        --top_;
        return;
    }
    (*frame).use_depth = parent.use_depth;
}

// Text (SVG 1.1 chapter 10, SVG Tiny 1.2 chapter 10). Text nodes stay in
// the XML sibling walk: a text element's frame opens the pen, and its
// runs, which are the text nodes of it and of its tspans, textPaths and
// anchors, move the pen in document order. Each run is cut where a
// character has an absolute position (a new text chunk) and outlined by
// the provider; a textArea's runs are cut into words and spaces instead,
// measured in the widths walk and placed on lines when the textArea
// closes.

// The innermost open text element that is a textArea (`area`) or has a
// textLength record; null when there is none.
const WalkFrame* Walker::text_holder(const bool area) const noexcept {
    for (std::size_t at = top_; at > 0U; --at) {
        const WalkFrame& holder = tables_.frames[at - 1U];
        if (!holder.text_content) break;
        if (area ? holder.area : holder.length_record != no_index) return &holder;
    }
    return nullptr;
}

// The style a run hands the provider: its element's text properties, with
// that element's own alignment-baseline.
TextStyle Walker::run_style(const WalkFrame& frame) const noexcept {
    TextStyle text = frame.style.in.text;
    if (frame.style.own.has_alignment) text.alignment = frame.style.own.alignment;
    text.spacing += frame.style.in.kerning;
    return text;
}

// A text-content frame opens: text and textArea begin a text element
// (the pen at the origin, a chunk due, no characters yet); every element
// records its first character, so that its position lists find theirs.
// A space still waiting for a character belongs to the text before this
// element, so this element's first character comes after it.
void Walker::open_text(const std::uint32_t node, const TextKind kind, const WalkFrame& parent,
                       WalkFrame& frame) noexcept {
    // Its position lists, counted once at inspect.
    for (std::size_t key = 0U; key < place_keys.size(); ++key) {
        PlaceCursor& cursor = frame.places[key];
        cursor = PlaceCursor{};
        cursor.list = trimmed(nodes_.attribute(node, place_keys[key]));
        cursor.rest = cursor.list;
        cursor.tokens = tables_.text_lists[node].tokens[key];
    }
    frame.text_path = parent.text_content ? parent.text_path : no_index;
    if (kind == TextKind::text || kind == TextKind::text_area) {
        finish_chunk();
        pen_ = Point{};
        chunk_due_ = true;
        characters_ = 0U;
        preceding_ = false;
        space_ = false;
        frame.text_root = true;
        text_rtl_ = frame.style.in.text.rtl;
        text_vertical_ = frame.style.in.text.vertical;
    } else if (pass_ == Pass::levels && chunk_open_ && !chunk_due_) {
        // An element inside an open paragraph adds its embedding there.
        push_embedding(frame, true);
    }
    const bool carried = space_ && preceding_ && !frame.style.in.preserve;
    frame.first_character = characters_ + (carried ? 1U : 0U);
    if (kind == TextKind::text_area) {
        frame.area = true;
        frame.first_segment = static_cast<std::uint32_t>(segments_);
        frame.area_x = length(node, "x", Axis::x, 0.0F, parent.viewport_width, parent.viewport_height);
        frame.area_y = length(node, "y", Axis::y, 0.0F, parent.viewport_width, parent.viewport_height);
        const bool auto_width = trimmed(nodes_.attribute(node, "width")) == "auto";
        const bool auto_height = trimmed(nodes_.attribute(node, "height")) == "auto";
        frame.area_width = auto_width ? 0.0F :
            length(node, "width", Axis::x, 0.0F, parent.viewport_width, parent.viewport_height);
        frame.area_height = auto_height ? 0.0F :
            length(node, "height", Axis::y, 0.0F, parent.viewport_width, parent.viewport_height);
        if (!(frame.area_width > 0.0F)) frame.area_width = 0.0F;
        if (!(frame.area_height > 0.0F)) frame.area_height = 0.0F;
        // The textArea's text is one bidi paragraph.
        chunk_due_ = false;
        open_paragraph();
        return;
    }
    if (kind == TextKind::text_path) {
        // The pen's x is now the distance along the path from startOffset.
        frame.text_path = node;
        pen_ = Point{};
        chunk_due_ = true;
    }
    bool sized = false;
    (void)nodes_.attribute(node, "textLength", sized);
    if (sized && kind != TextKind::none) {
        if (lengths_ >= tables_.lengths.size()) {
            fail(ReadError::draws_exceeded);
            return;
        }
        frame.length_record = static_cast<std::uint32_t>(lengths_);
        ++lengths_;
        frame.target_length =
            length(node, "textLength", Axis::x, 0.0F, parent.viewport_width, parent.viewport_height);
        frame.stretch = trimmed(nodes_.attribute(node, "lengthAdjust")) == "spacingAndGlyphs";
    }
}

// SVG 1.1 10.15. xml:space="default": line feeds go, tabs are spaces,
// spaces before the element's first character and after its last go, and
// a row of spaces is one. A space is held until a character follows it,
// perhaps in a later run. "preserve": line feeds and tabs are spaces, and
// every space stays. The result lives in the scratch table until the next
// run.
std::string_view Walker::collapsed(const std::string_view raw, const bool preserve) noexcept {
    if (raw.size() + 1U > tables_.scratch.size()) {
        fail(ReadError::internal);
        return std::string_view();
    }
    char* const out = tables_.scratch.data();
    std::size_t used = 0U;
    for (const char character : raw) {
        if (preserve) {
            const bool blank = character == '\n' || character == '\r' || character == '\t';
            out[used] = blank ? ' ' : character;
            ++used;
            preceding_ = true;
            continue;
        }
        if (character == '\n' || character == '\r') continue;
        if (character == ' ' || character == '\t') {
            if (preceding_) space_ = true;
            continue;
        }
        if (space_) {
            out[used] = ' ';
            ++used;
            space_ = false;
        }
        out[used] = character;
        ++used;
        preceding_ = true;
    }
    if (preserve) space_ = false;
    const std::string_view value(out, used);
    return value;
}

std::uint32_t character_count(const std::string_view value) noexcept {
    std::uint32_t count = 0U;
    for (const char byte : value) {
        if ((static_cast<unsigned char>(byte) & 0xC0U) != 0x80U) ++count;
    }
    return count;
}

// The byte after the character that starts at `at`.
std::size_t next_character(const std::string_view value, std::size_t at) noexcept {
    ++at;
    while (at < value.size() && (static_cast<unsigned char>(value[at]) & 0xC0U) == 0x80U) ++at;
    return at;
}

// The places of the run's characters, [characters_, characters_ + count)
// of the text element: none when no open element has a position list.
// `reach` is how many of them a list can reach (a rotate list reaches
// all); only those are placed, so a long run with short lists needs no
// more room than the lists do.
Walker::Places Walker::resolve_places(const std::uint32_t count, std::uint32_t& reach) noexcept {
    reach = 0U;
    for (std::size_t at = top_; at > 0U; --at) {
        const WalkFrame& holder = tables_.frames[at - 1U];
        if (!holder.text_content) break;
        const std::int64_t offset = static_cast<std::int64_t>(characters_) -
                                    static_cast<std::int64_t>(holder.first_character);
        for (std::size_t key = 0U; key < place_keys.size(); ++key) {
            const PlaceCursor& cursor = holder.places[key];
            if (cursor.list.empty()) continue;
            const std::int64_t values = static_cast<std::int64_t>(cursor.tokens);
            const std::int64_t reached = key == 4U ? static_cast<std::int64_t>(count) : values - offset;
            const std::int64_t bounded = reached < static_cast<std::int64_t>(count) ? reached :
                                                                                     static_cast<std::int64_t>(count);
            if (bounded > static_cast<std::int64_t>(reach)) reach = static_cast<std::uint32_t>(bounded);
        }
    }
    if (reach == 0U) return Places::none;
    if (reach > tables_.places.size() || reach > tables_.positions.size()) return Places::refused;
    for (std::uint32_t index = 0U; index < reach; ++index) tables_.places[index] = CharacterPlace{};
    for (std::size_t key = 0U; key < place_keys.size(); ++key) {
        for (std::size_t at = top_; at > 0U; --at) {
            WalkFrame& holder = tables_.frames[at - 1U];
            if (!holder.text_content) break;
            if (holder.places[key].list.empty()) continue;
            if (!place_list(holder, key, reach)) return Places::refused;
        }
    }
    return Places::placed;
}

// One element's list for one key: its entry i is the place of the
// element's character i. A character already placed by a nearer element
// keeps that place. rotate's last value holds for the element's
// characters past its list.
//
// The entries before the run's first character are read as well (their
// values are checked, and rotate's last value carries), but a frame's runs
// come in character order, so the frame's cursor holds what earlier runs
// read and this one resumes there: an entry is read once a frame. What an
// entry refuses is not passed, so a later run meets it again, as it did
// when every run read the list from its start.
bool Walker::place_list(WalkFrame& holder, const std::size_t key, const std::uint32_t count) noexcept {
    const std::uint8_t bit = static_cast<std::uint8_t>(1U << key);
    // The list entry of the run's first character (negative when that
    // character is a space carried from before the element).
    const std::int64_t offset = static_cast<std::int64_t>(characters_) -
                                static_cast<std::int64_t>(holder.first_character);
    PlaceCursor& cursor = holder.places[key];
    // The cursor stands for this run only when every entry it passed lies
    // before the run's characters (always, as characters only grow).
    if (cursor.index != 0 && cursor.index > offset) {
        cursor.rest = cursor.list;
        cursor.index = 0;
        cursor.last = 0.0F;
        cursor.any = false;
    }
    std::string_view values = cursor.rest;
    std::int64_t index = cursor.index;
    float last = cursor.last;
    bool any = cursor.any;
    while (!values.empty()) {
        const std::int64_t character = index - offset;
        if (character >= static_cast<std::int64_t>(count)) break;
        const std::size_t end = values.find_first_of(", \t\r\n");
        const std::string_view token = values.substr(0, end);
        float value = 0.0F;
        if (key == 4U) {
            double angle = 0.0;
            if (!parse_number(token, angle) || std::abs(angle) > 360000.0) return false;
            value = static_cast<float>(angle);
        } else {
            Length unit{};
            if (!parse_length(token, unit)) return false;
            const double em = static_cast<double>(holder.style.in.text.size);
            bool relative = false;
            const double resolved_length = unit.unit == Unit::em ? unit.value * em :
                unit.unit == Unit::ex ? unit.value * em * 0.5 :
                resolve_length(unit, holder.viewport_width, holder.viewport_height,
                               key % 2U == 0U ? Axis::x : Axis::y, relative);
            if (!std::isfinite(resolved_length) || std::abs(resolved_length) > 1.0e9) return false;
            value = static_cast<float>(resolved_length);
        }
        last = value;
        any = true;
        if (character >= 0) {
            CharacterPlace& place = tables_.places[static_cast<std::size_t>(character)];
            if ((place.set & bit) == 0U) {
                place.set = static_cast<std::uint8_t>(place.set | bit);
                if (key == 0U) place.x = value;
                if (key == 1U) place.y = value;
                if (key == 2U) place.dx = value;
                if (key == 3U) place.dy = value;
                if (key == 4U) place.rotation = value;
            }
        }
        ++index;
        if (end == std::string_view::npos) {
            values = std::string_view();
        } else {
            values = trimmed(values.substr(end));
            if (values.starts_with(',')) {
                values = trimmed(values.substr(1));
                // Refused at this entry: the cursor stays before it.
                if (values.empty()) return false;
            }
        }
        cursor.rest = values;
        cursor.index = index;
        cursor.last = last;
        cursor.any = any;
    }
    if (key == 4U && any) {
        const std::int64_t first = index - offset > 0 ? index - offset : 0;
        for (std::int64_t character = first; character < static_cast<std::int64_t>(count); ++character) {
            CharacterPlace& place = tables_.places[static_cast<std::size_t>(character)];
            if ((place.set & bit) != 0U) continue;
            place.set = static_cast<std::uint8_t>(place.set | bit);
            place.rotation = last;
        }
    }
    return true;
}

// The provider's positions for characters [first, end) of the run. The
// first character's dx and dy move the run's origin (the reader's), but
// not on a path, where the provider places every glyph.
void Walker::run_positions(const std::uint32_t first, const std::uint32_t end, const bool keep_first,
                           TextStyle& text) noexcept {
    std::size_t used = 0U;
    for (std::uint32_t index = first; index < end; ++index) {
        const CharacterPlace& place = tables_.places[index];
        TextPosition& entry = tables_.positions[index - first];
        entry = TextPosition{};
        bool moves = false;
        if (index != first || keep_first) {
            if ((place.set & place_dx) != 0U) entry.x = place.dx;
            if ((place.set & place_dy) != 0U) entry.y = place.dy;
            moves = (place.set & (place_dx | place_dy)) != 0U;
        }
        if ((place.set & place_rotate) != 0U) {
            entry.rotation = place.rotation;
            entry.rotated = true;
            moves = true;
        }
        if (moves) used = index - first + 1U;
    }
    text.positions = tables_.positions.first(used);
}

// The path a textPath's runs follow: the path element it references, or
// its own path attribute (SVG 2), with where on it the text starts.
bool Walker::path_style(const std::uint32_t path_node, const WalkFrame& frame, TextStyle& text) noexcept {
    std::string_view id{};
    const std::uint32_t target = parse_href(nodes_.href(path_node), id) ? find_id(id) : no_index;
    if (target != no_index && tables_.tags[target] == Tag::path) {
        text.path = nodes_.attribute(target, "d");
        text.path_map = transform_of(target, "transform");
    } else {
        text.path = nodes_.attribute(path_node, "path");
    }
    if (text.path.empty()) {
        skip(Skipped::invalid_reference);
        return false;
    }
    if (text.path.size() > limits_.input_bytes - text_bytes_) {
        fail(ReadError::input_too_large);
        return false;
    }
    text_bytes_ += text.path.size();
    Length offset{};
    const std::string_view start = nodes_.attribute(path_node, "startOffset");
    if (!start.empty() && !parse_length(start, offset)) skip(Skipped::invalid_value);
    text.offset_fraction = offset.unit == Unit::percent;
    text.start_offset = text.offset_fraction ? static_cast<float>(offset.value / 100.0) :
        length(path_node, "startOffset", Axis::x, 0.0F, frame.viewport_width, frame.viewport_height);
    return true;
}

void Walker::text_node(const std::uint32_t node, const WalkFrame& frame) noexcept {
    if (options_.text == nullptr) return;
    const std::string_view raw = nodes_.text(node);
    if (raw.size() > limits_.input_bytes - text_bytes_) {
        fail(ReadError::input_too_large);
        return;
    }
    text_bytes_ += raw.size();
    const std::string_view value = collapsed(raw, frame.style.in.preserve);
    if (value.empty()) return;
    if (text_holder(true) != nullptr) {
        area_run(value, frame);
        return;
    }
    const std::uint32_t count = character_count(value);
    std::uint32_t reach = 0U;
    const Places places = resolve_places(count, reach);
    if (places == Places::refused) {
        skip(Skipped::invalid_value);
        skip(Skipped::text);
        characters_ += count;
        return;
    }
    // A new chunk at each character with an absolute position.
    std::uint32_t first = 0U;
    std::size_t first_byte = 0U;
    while (first < count && error_ == ReadError::none) {
        std::uint32_t end = first + 1U;
        std::size_t end_byte = next_character(value, first_byte);
        while (end < reach && (tables_.places[end].set & (place_x | place_y)) == 0U) {
            end_byte = next_character(value, end_byte);
            ++end;
        }
        if (end >= reach) {
            end = count;
            end_byte = value.size();
        }
        line_run(value.substr(first_byte, end_byte - first_byte), frame, first, end, reach);
        first = end;
        first_byte = end_byte;
    }
    characters_ += count;
}

// The lengths walk: the run's advance and characters count toward every
// open textLength element holding them.
void Walker::record_length(const float advance, const std::uint32_t first, const std::uint32_t end) noexcept {
    for (std::size_t at = top_; at > 0U; --at) {
        const WalkFrame& holder = tables_.frames[at - 1U];
        if (!holder.text_content) break;
        if (holder.length_record == no_index) continue;
        LengthEntry& entry = tables_.lengths[holder.length_record];
        entry.natural += advance;
        const std::uint32_t start = characters_ + first;
        const std::uint32_t own = start < holder.first_character ? holder.first_character : start;
        if (characters_ + end > own) entry.characters += characters_ + end - own;
    }
}

// A chunk begins (an absolute position, a new text element or a textPath
// and the text after it): the one before is finished, and this one's
// anchor recorded with its paragraph.
void Walker::begin_chunk(const WalkFrame& frame) noexcept {
    finish_chunk();
    if (chunks_ >= tables_.advances.size()) {
        fail(ReadError::visits_exceeded);
        return;
    }
    current_chunk_ = chunks_;
    ++chunks_;
    anchor_ = frame.style.in.anchor;
    chunk_due_ = false;
    open_paragraph();
}

// A paragraph opens (a chunk, or a textArea's text): its origin, its first
// run and its base direction. In the levels walk its text starts afresh
// with the embeddings of the elements open around it, outermost first.
void Walker::open_paragraph() noexcept {
    chunk_open_ = true;
    chunk_origin_ = pen_;
    chunk_first_part_ = parts_;
    chunk_rtl_ = text_rtl_;
    bidi_used_ = 0U;
    if (pass_ != Pass::levels) return;
    std::size_t outer = top_;
    while (outer > 0U && tables_.frames[outer - 1U].text_content) --outer;
    for (std::size_t at = outer; at < top_; ++at) push_embedding(tables_.frames[at], true);
}

// The paragraph ends: the levels walk cuts its runs into pieces; the
// widths walk, for a chunk, puts them in visual order.
void Walker::finish_chunk() noexcept {
    if (!chunk_open_) return;
    chunk_open_ = false;
    if (pass_ == Pass::levels) {
        split_parts();
        return;
    }
    if (pass_ != Pass::widths) return;
    std::size_t count = 0U;
    for (std::size_t index = chunk_first_part_; index < parts_ && index < tables_.parts.size(); ++index) {
        const Part& part = tables_.parts[index];
        for (std::uint32_t piece = 0U; piece < part.pieces && count < tables_.order.size(); ++piece) {
            tables_.order[count] = part.first_piece + piece;
            ++count;
        }
    }
    visual_order(count, 0.0F);
}

// A text-content element closes: its embedding ends (levels walk), a
// textPath's text is finished and the pen goes to its path's end, and a
// text element's or a textArea's paragraph ends.
void Walker::close_text(const WalkFrame& frame) noexcept {
    if (pass_ == Pass::levels && chunk_open_) push_embedding(frame, false);
    if (frame.text_path == frame.node) end_text_path(frame);
    if (!frame.text_root) return;
    if (frame.area) {
        if (chunk_open_ && pass_ == Pass::levels) split_parts();
        chunk_open_ = false;
        finish_area(frame);
        return;
    }
    finish_chunk();
}

// The explicit formatting characters (UAX #9) of an element's
// unicode-bidi in its direction, as it opens or closes.
void Walker::push_embedding(const WalkFrame& frame, const bool opening) noexcept {
    const std::uint8_t kind = frame.style.own.unicode_bidi;
    const bool rtl = frame.style.in.text.rtl;
    std::string_view codes{};
    if (opening) {
        switch (kind) {
        case 1U: codes = rtl ? "\xE2\x80\xAB" : "\xE2\x80\xAA"; break;
        case 2U: codes = rtl ? "\xE2\x80\xAE" : "\xE2\x80\xAD"; break;
        case 3U: codes = rtl ? "\xE2\x81\xA7" : "\xE2\x81\xA6"; break;
        case 4U: codes = rtl ? "\xE2\x81\xA7\xE2\x80\xAE" : "\xE2\x81\xA6\xE2\x80\xAD"; break;
        case 5U: codes = "\xE2\x81\xA8"; break;
        default: break;
        }
    } else {
        switch (kind) {
        case 1U:
        case 2U: codes = "\xE2\x80\xAC"; break;
        case 3U:
        case 5U: codes = "\xE2\x81\xA9"; break;
        case 4U: codes = "\xE2\x80\xAC\xE2\x81\xA9"; break;
        default: break;
        }
    }
    append_paragraph(codes);
}

void Walker::append_paragraph(const std::string_view text) noexcept {
    if (text.empty() || text.size() > tables_.bidi_text.size() - bidi_used_) return;
    std::memcpy(tables_.bidi_text.data() + bidi_used_, text.data(), text.size());
    bidi_used_ += text.size();
}

// The levels walk: a run's text joins its paragraph (when it fits).
void Walker::collect_part(const std::uint32_t part, const std::string_view value,
                          const std::uint32_t characters) noexcept {
    if (part == no_index) return;
    Part& entry = tables_.parts[part];
    entry = Part{};
    entry.bytes = static_cast<std::uint32_t>(value.size());
    entry.characters = characters;
    if (!chunk_open_ || value.size() > tables_.bidi_text.size() - bidi_used_) return;
    entry.buffer = static_cast<std::uint32_t>(bidi_used_);
    append_paragraph(value);
}

// The levels walk ends a paragraph: the provider gives its levels, and
// each of its runs is cut where the level changes. A run whose pieces do
// not fit is laid out whole at the pen, as is every run of a paragraph
// that is left to right throughout.
void Walker::split_parts() noexcept {
    if (bidi_used_ == 0U || options_.text == nullptr) return;
    const std::string_view text(tables_.bidi_text.data(), bidi_used_);
    const std::span<std::uint8_t> levels = tables_.bidi_levels.first(bidi_used_);
    if (!(*options_.text).levels(text, chunk_rtl_, levels)) {
        for (std::uint8_t& level : levels) level = static_cast<std::uint8_t>(chunk_rtl_ ? 1U : 0U);
    }
    // A paragraph left to right throughout is laid out at the pen, as a
    // document without bidi lays it out: its drawing does not depend on
    // whether other text needed the levels walk.
    for (std::size_t index = chunk_first_part_; index < parts_ && index < tables_.parts.size(); ++index) {
        join_context(tables_.parts[index], text);
    }
    bool reordered = false;
    for (const std::uint8_t level : levels) reordered = reordered || level != 0U;
    if (!reordered) return;
    for (std::size_t index = chunk_first_part_; index < parts_ && index < tables_.parts.size(); ++index) {
        Part& part = tables_.parts[index];
        if (part.buffer == no_index) continue;
        const std::string_view own = text.substr(part.buffer, part.bytes);
        part.first_piece = static_cast<std::uint32_t>(pieces_);
        bool fits = true;
        std::size_t byte = 0U;
        std::uint32_t character = 0U;
        while (byte < own.size()) {
            if (pieces_ >= tables_.pieces.size()) {
                fits = false;
                break;
            }
            Piece& piece = tables_.pieces[pieces_];
            ++pieces_;
            piece = Piece{};
            piece.byte = static_cast<std::uint32_t>(byte);
            piece.character = character;
            piece.level = levels[part.buffer + byte];
            while (byte < own.size() && levels[part.buffer + byte] == piece.level) {
                byte = next_character(own, byte);
                ++character;
            }
            piece.bytes = static_cast<std::uint32_t>(byte) - piece.byte;
            piece.characters = character - piece.character;
        }
        if (!fits) {
            pieces_ = part.first_piece;
            part.buffer = no_index;
            continue;
        }
        part.pieces = static_cast<std::uint32_t>(pieces_) - part.first_piece;
    }
}

// UAX #9 rule L2 over the pieces order[0, count), given in logical order:
// from the highest level down to the lowest odd one, each row of pieces at
// that level or above is reversed. Then each piece's offset is where it
// begins, the first at `start`.
void Walker::visual_order(const std::size_t count, const float start) noexcept {
    const std::span<std::uint32_t> order = tables_.order.first(count);
    unsigned int highest = 0U;
    unsigned int lowest_odd = 255U;
    for (const std::uint32_t index : order) {
        const unsigned int level = tables_.pieces[index].level;
        if (level > highest) highest = level;
        if ((level & 1U) != 0U && level < lowest_odd) lowest_odd = level;
    }
    for (unsigned int level = highest; level >= lowest_odd && level > 0U; --level) {
        std::size_t at = 0U;
        while (at < count) {
            if (tables_.pieces[order[at]].level < level) {
                ++at;
                continue;
            }
            std::size_t end = at;
            while (end < count && tables_.pieces[order[end]].level >= level) ++end;
            std::reverse(order.begin() + static_cast<std::ptrdiff_t>(at),
                         order.begin() + static_cast<std::ptrdiff_t>(end));
            at = end;
        }
    }
    float x = start;
    for (const std::uint32_t index : order) {
        Piece& piece = tables_.pieces[index];
        piece.offset = x;
        x += piece.width;
    }
}

// The current chunk's start along its line (its left, or its top in
// vertical text): its origin less the anchor's share of the width the
// widths walk measured. Right to left, text-anchor start puts the chunk's
// right edge at the origin.
float Walker::chunk_start(const bool vertical) const noexcept {
    const float width = tables_.advances[current_chunk_];
    const float origin = vertical ? chunk_origin_.y : chunk_origin_.x;
    const float share = chunk_rtl_ ? 1.0F - anchor_ : anchor_;
    const float start = origin - share * width;
    return start;
}

// Characters [first, end) of the run, one chunk's part of it. Characters
// past `reach` have no place of their own. The first character's dx and
// dy move the pen (along the line they widen the chunk, before the run's
// first piece); then each piece of one bidi level is placed, or the run
// whole when it has none.
void Walker::line_run(const std::string_view value, const WalkFrame& frame, const std::uint32_t first,
                      const std::uint32_t end, const std::uint32_t reach) noexcept {
    const bool on_path = frame.text_path != no_index;
    const bool vertical = text_vertical_;
    float head = 0.0F;
    if (first < reach) {
        const CharacterPlace& place = tables_.places[first];
        if ((place.set & place_x) != 0U) pen_.x = place.x;
        if ((place.set & place_y) != 0U) pen_.y = place.y;
        if ((place.set & (place_x | place_y)) != 0U) chunk_due_ = true;
        if (!on_path) {
            const float dx = (place.set & place_dx) != 0U ? place.dx : 0.0F;
            const float dy = (place.set & place_dy) != 0U ? place.dy : 0.0F;
            head = vertical ? dy : dx;
            if (vertical) {
                pen_.x += dx;
            } else {
                pen_.y += dy;
            }
        }
    }
    if (chunk_due_) begin_chunk(frame);
    if (error_ != ReadError::none) return;
    const std::uint32_t part = parts_ < tables_.parts.size() ? static_cast<std::uint32_t>(parts_) : no_index;
    ++parts_;
    if (pass_ == Pass::levels) {
        collect_part(part, value, end - first);
        return;
    }
    set_join(value, part);
    if (part == no_index || tables_.parts[part].pieces == 0U) {
        Piece whole{};
        whole.bytes = static_cast<std::uint32_t>(value.size());
        whole.characters = end - first;
        line_piece(value, frame, first, reach, whole, head, false);
        return;
    }
    const Part& entry = tables_.parts[part];
    for (std::uint32_t index = 0U; index < entry.pieces && error_ == ReadError::none; ++index) {
        Piece& piece = tables_.pieces[entry.first_piece + index];
        join_offset_ = piece.byte;
        line_piece(value.substr(piece.byte, piece.bytes), frame, first, reach, piece, index == 0U ? head : 0.0F,
                   true);
    }
}

// One piece of a run: measured in the widths walk, placed in the counting
// and writing walks at its visual place in the chunk (`ordered`) or, for a
// run laid out whole, at the pen.
void Walker::line_piece(const std::string_view value, const WalkFrame& frame, const std::uint32_t first,
                        const std::uint32_t reach, Piece& piece, const float head, const bool ordered) noexcept {
    TextStyle text = run_style(frame);
    const bool on_path = frame.text_path != no_index;
    // On a path the pen's x is the distance along it and its y the move
    // across it, in vertical text too.
    const bool vertical = text_vertical_;
    const bool down = vertical && !on_path;
    text.vertical = vertical;
    const std::uint32_t begin = first + piece.character;
    const std::uint32_t finish = begin + piece.characters;
    if (begin < reach) run_positions(begin, finish < reach ? finish : reach, on_path || piece.character != 0U, text);
    if (ordered) {
        text.rtl = (piece.level & 1U) != 0U;
        text.ordered = true;
    }
    float& along = down ? pen_.y : pen_.x;
    float& across = down ? pen_.x : pen_.y;
    if (!(text.size > 0.0F)) {
        if (!ordered) along += head;
        return;
    }
    // textLength: the nearest element with one stretches its glyphs or
    // shares out the difference after each of its characters but its last.
    const WalkFrame* const sized = text_holder(false);
    // The lengths walk measures only what a textLength holds.
    if (pass_ == Pass::lengths && sized == nullptr) return;
    float extra = 0.0F;
    bool holds_last = false;
    if (sized != nullptr && pass_ != Pass::lengths) {
        const LengthEntry& entry = tables_.lengths[(*sized).length_record];
        const float target = (*sized).target_length;
        if ((*sized).stretch) {
            const float ratio = entry.natural > 0.0F ? target / entry.natural : 1.0F;
            if (std::isfinite(ratio) && ratio > 0.0F) text.scale = ratio;
        } else if (entry.characters > 1U) {
            extra = (target - entry.natural) / static_cast<float>(entry.characters - 1U);
            if (!std::isfinite(extra)) extra = 0.0F;
            text.spacing += extra;
            holds_last = characters_ + finish == (*sized).first_character + entry.characters;
        }
    }
    if (on_path && !path_style(frame.text_path, frame, text)) {
        skip(Skipped::text);
        return;
    }
    // The chunk's anchor and visual order, from the widths walk's measures.
    const bool measured = pass_ == Pass::count || pass_ == Pass::write;
    const float shift = measured ? anchor_ * tables_.advances[current_chunk_] : 0.0F;
    float start = 0.0F;
    if (ordered) {
        start = (measured ? chunk_start(down) + piece.offset : 0.0F) + head;
    } else {
        along += head;
        start = text.rtl ? along + shift : along - shift;
    }
    if (on_path) {
        text.path_advance = start;
        // Across the path: down (horizontal) or right (vertical).
        text.baseline_shift += vertical ? pen_.y : -pen_.y;
    }
    TextOutline outline{};
    if (!shape_run(value, text, outline)) {
        skip(Skipped::text);
        return;
    }
    const float advance = holds_last ? outline.advance - extra : outline.advance;
    if (pass_ == Pass::widths) {
        tables_.advances[current_chunk_] += head + advance;
        piece.width = head + advance;
    }
    if (pass_ == Pass::lengths) record_length(advance, begin, finish);
    if (!ordered && text.rtl && !on_path) start = along - advance + shift;
    const float line = across;
    if (ordered) {
        along += chunk_rtl_ ? -(head + advance) : head + advance;
    } else {
        along += text.rtl ? -advance : advance;
    }
    across += outline.rise;
    if (!measured || !frame.selected || !frame.style.in.visible) return;
    const Map placed = on_path ? frame.map
                               : multiply(frame.map, down ? translation(line, start) : translation(start, line));
    draw_run(frame, outline, placed, value, text);
}

// After a textPath the pen stands at the end of its path (in the text's
// user space), where a new chunk begins.
void Walker::end_text_path(const WalkFrame& frame) noexcept {
    finish_chunk();
    chunk_due_ = true;
    std::string_view id{};
    const std::uint32_t target = parse_href(nodes_.href(frame.node), id) ? find_id(id) : no_index;
    if (target == no_index || tables_.tags[target] != Tag::path) return;
    const std::string_view data = nodes_.attribute(target, "d");
    const stxlib::MutableView<stxlib::path_data::Verb> verbs(tables_.scratch_verbs.data(), tables_.scratch_verbs.size());
    const stxlib::MutableView<stxlib::path_data::Point> points(tables_.scratch_points.data(),
                                                             tables_.scratch_points.size());
    const stxlib::path_data::Result read =
        stxlib::path_data::read(stxlib::View<char>(data.data(), data.size()), verbs, points);
    if (read.verb_count == 0U || read.point_count == 0U) return;
    // The last point drawn; after a close, its subpath's start.
    std::size_t point = 0U;
    std::size_t start = 0U;
    std::size_t last = 0U;
    for (std::size_t index = 0U; index < read.verb_count; ++index) {
        const stxlib::path_data::Verb verb = tables_.scratch_verbs[index];
        const std::uint32_t taken = stxlib::path_data::points_of(verb);
        if (verb == stxlib::path_data::Verb::close) {
            last = start;
            continue;
        }
        point += taken;
        if (point == 0U || point > read.point_count) return;
        last = point - 1U;
        if (verb == stxlib::path_data::Verb::move) start = last;
    }
    const stxlib::path_data::Point& end = tables_.scratch_points[last];
    const Map map = transform_of(target, "transform");
    const float x = static_cast<float>(end.x);
    const float y = static_cast<float>(end.y);
    pen_ = Point{map.a * x + map.c * y + map.e, map.b * x + map.d * y + map.f};
}

// A run's outline: the provider's, or an SVG font's (the reader's own).
bool Walker::shape_run(const std::string_view value, const TextStyle& text, TextOutline& outline) noexcept {
    run_font_ = font_for(text);
    if (run_font_ != no_index) {
        (*options_.text).font_run(value);
        const bool laid = svg_font_run(value, text, outline, nullptr, Map{}, 0.0F);
        return laid;
    }
    const bool shaped = (*options_.text).outline(value, text, outline) && std::isfinite(outline.advance) &&
                        std::isfinite(outline.rise);
    return shaped;
}

// Draws the run shape_run last measured.
void Walker::draw_run(const WalkFrame& frame, const TextOutline& outline, const Map& map,
                      const std::string_view value, const TextStyle& text) noexcept {
    if (run_font_ == no_index) {
        draw_outline(frame, outline, map);
        return;
    }
    TextOutline drawn{};
    const float total = outline.advance;
    if (!svg_font_run(value, text, drawn, &frame, map, total)) {
        skip(Skipped::text);
        return;
    }
    TextOutline lines{};
    lines.lines = drawn.lines;
    draw_outline(frame, lines, map);
}

namespace {

bool same_name(const std::string_view left, const std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0U; index < left.size(); ++index) {
        char a = left[index];
        char b = right[index];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

// One family name of a list, unquoted.
std::string_view family_name(std::string_view name) noexcept {
    name = trimmed(name);
    if (name.size() >= 2U && (name.front() == '\'' || name.front() == '"') && name.back() == name.front()) {
        name = name.substr(1U, name.size() - 2U);
    }
    return name;
}

bool generic_family(const std::string_view name) noexcept {
    const bool generic = same_name(name, "serif") || same_name(name, "sans-serif") ||
                         same_name(name, "monospace") || same_name(name, "cursive") ||
                         same_name(name, "fantasy") || same_name(name, "system-ui");
    return generic;
}

// The first scalar of UTF-8 `text` and its bytes; 0xFFFD for a bad byte.
std::uint32_t first_scalar(const std::string_view text, std::size_t& bytes) noexcept {
    bytes = 0U;
    if (text.empty()) return 0U;
    const unsigned int lead = static_cast<unsigned char>(text[0]);
    std::size_t length = lead < 0x80U ? 1U : lead >= 0xF0U ? 4U : lead >= 0xE0U ? 3U : lead >= 0xC0U ? 2U : 1U;
    if (length > text.size()) length = 1U;
    std::uint32_t scalar = length == 1U ? lead : length == 2U ? (lead & 0x1FU) : length == 3U ? (lead & 0x0FU) :
                                                                                               (lead & 0x07U);
    for (std::size_t index = 1U; index < length; ++index) {
        scalar = (scalar << 6U) | (static_cast<unsigned char>(text[index]) & 0x3FU);
    }
    bytes = length;
    if (length == 1U && lead >= 0x80U) scalar = 0xFFFDU;
    return scalar;
}

// Arabic joining types (Unicode's ArabicShaping.txt; STXlib holds no
// table of them): transparent from STXlib's general category (Mn, Me and
// Cf, less the prepended concatenation marks), join-causing for the
// joiner and tatweel, and for the letters of the Arabic blocks right-
// joining by the list below, non-joining for the few listed, dual-joining
// otherwise. Presentation forms (U+FB50 to U+FDFF, U+FE70 to U+FEFF) are
// already shaped: non-joining.
enum class Joining : std::uint8_t {
    none = 0,
    right,
    left,
    dual,
    causing,
    transparent,
};

struct JoiningRange final {
    std::uint32_t first;
    std::uint32_t last;
};

constexpr std::array<JoiningRange, 24> right_joining{{
    {0x0622U, 0x0625U}, {0x0627U, 0x0627U}, {0x0629U, 0x0629U}, {0x062FU, 0x0632U}, {0x0648U, 0x0648U},
    {0x0671U, 0x0673U}, {0x0675U, 0x0677U}, {0x0688U, 0x0699U}, {0x06C0U, 0x06C0U}, {0x06C3U, 0x06CBU},
    {0x06CDU, 0x06CDU}, {0x06CFU, 0x06CFU}, {0x06D2U, 0x06D3U}, {0x06D5U, 0x06D5U}, {0x06EEU, 0x06EFU},
    {0x0759U, 0x075BU}, {0x076BU, 0x076CU}, {0x0771U, 0x0771U}, {0x0773U, 0x0774U}, {0x0778U, 0x0779U},
    {0x08AAU, 0x08ACU}, {0x08AEU, 0x08AEU}, {0x08B1U, 0x08B2U}, {0x08B9U, 0x08B9U},
}};

constexpr std::array<std::uint32_t, 3> non_joining_letters{0x0621U, 0x0674U, 0x08ADU};

Joining joining_of(const std::uint32_t scalar) noexcept {
    if (scalar == 0x200DU || scalar == 0x0640U || scalar == 0x07FAU) return Joining::causing;
    if (scalar == 0x200CU) return Joining::none;
    const bool prepended = (scalar >= 0x0600U && scalar <= 0x0605U) || scalar == 0x06DDU || scalar == 0x08E2U;
    const stxlib::text::GeneralCategory category = stxlib::text::general_category(scalar);
    if (!prepended && (category == stxlib::text::GeneralCategory::nonspacing_mark ||
                       category == stxlib::text::GeneralCategory::enclosing_mark ||
                       category == stxlib::text::GeneralCategory::format)) {
        return Joining::transparent;
    }
    const bool arabic = (scalar >= 0x0600U && scalar <= 0x06FFU) || (scalar >= 0x0750U && scalar <= 0x077FU) ||
                        (scalar >= 0x08A0U && scalar <= 0x08FFU);
    if (!arabic || prepended || category != stxlib::text::GeneralCategory::other_letter) return Joining::none;
    for (const std::uint32_t letter : non_joining_letters) {
        if (letter == scalar) return Joining::none;
    }
    for (const JoiningRange& range : right_joining) {
        if (scalar >= range.first && scalar <= range.last) return Joining::right;
    }
    return Joining::dual;
}

// The joining of the nearest character before byte `at`, or after byte
// `from`, that is not transparent; `outside` when there is none in `text`.
Joining joining_before(const std::string_view text, std::size_t at, const Joining outside) noexcept {
    while (at > 0U) {
        std::size_t start = at - 1U;
        while (start > 0U && (static_cast<unsigned char>(text[start]) & 0xC0U) == 0x80U) --start;
        std::size_t bytes = 0U;
        const Joining joining = joining_of(first_scalar(text.substr(start), bytes));
        if (joining != Joining::transparent) return joining;
        at = start;
    }
    return outside;
}

Joining joining_after(const std::string_view text, std::size_t from, const Joining outside) noexcept {
    while (from < text.size()) {
        std::size_t bytes = 0U;
        const Joining joining = joining_of(first_scalar(text.substr(from), bytes));
        if (joining != Joining::transparent) return joining;
        from += bytes == 0U ? 1U : bytes;
    }
    return outside;
}

// The arabic-form of the character at byte `at` (`scalar`, `bytes` long):
// 0 for one that does not join, else isolated (1), initial (2), medial (3)
// or terminal (4), by whether it joins the characters on either side
// (past the ends of `text`, the joining `before_text` and `after_text`).
std::uint8_t arabic_form_at(const std::string_view text, const std::size_t at, const std::uint32_t scalar,
                            const std::size_t bytes, const Joining before_text, const Joining after_text) noexcept {
    const Joining own = joining_of(scalar);
    if (own == Joining::none || own == Joining::transparent) return 0U;
    const Joining before = joining_before(text, at, before_text);
    const Joining after = joining_after(text, at + bytes, after_text);
    const bool joins_before = (own == Joining::right || own == Joining::dual || own == Joining::causing) &&
                              (before == Joining::left || before == Joining::dual || before == Joining::causing);
    const bool joins_after = (own == Joining::left || own == Joining::dual || own == Joining::causing) &&
                             (after == Joining::right || after == Joining::dual || after == Joining::causing);
    const unsigned int form = joins_before && joins_after ? 3U : joins_before ? 4U : joins_after ? 2U : 1U;
    return static_cast<std::uint8_t>(form);
}

// Whether a glyph's lang list holds the text's language (a prefix at a
// subtag boundary, as xml:lang matching).
bool language_fits(std::string_view list, const std::string_view language) noexcept {
    while (!list.empty()) {
        const std::size_t comma = list.find(',');
        const std::string_view entry = trimmed(list.substr(0U, comma));
        list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1U);
        if (entry.empty() || entry.size() > language.size()) continue;
        if (!same_name(language.substr(0U, entry.size()), entry)) continue;
        if (language.size() == entry.size() || language[entry.size()] == '-') return true;
    }
    return false;
}

std::uint32_t hex_value(const std::string_view digits, const char wildcard) noexcept {
    std::uint32_t value = 0U;
    for (const char digit : digits) {
        unsigned int nibble = 0U;
        if (digit >= '0' && digit <= '9') {
            nibble = static_cast<unsigned int>(digit - '0');
        } else if (digit >= 'a' && digit <= 'f') {
            nibble = static_cast<unsigned int>(digit - 'a' + 10);
        } else if (digit >= 'A' && digit <= 'F') {
            nibble = static_cast<unsigned int>(digit - 'A' + 10);
        } else if (digit == '?') {
            nibble = wildcard == '0' ? 0U : 15U;
        } else {
            return 0xFFFFFFFFU;
        }
        if (value > 0x10FFFFU) return 0xFFFFFFFFU;
        value = (value << 4U) | nibble;
    }
    return value;
}

} // namespace

// The SVG font a run takes: the first family of its list that names one,
// before any generic family.
std::uint32_t Walker::font_for(const TextStyle& text) const noexcept {
    if (tables_.fonts.empty()) return no_index;
    std::string_view names = text.family;
    while (!names.empty()) {
        const std::size_t comma = names.find(',');
        const std::string_view name = family_name(names.substr(0U, comma));
        names = comma == std::string_view::npos ? std::string_view() : names.substr(comma + 1U);
        if (name.empty()) continue;
        if (generic_family(name)) return no_index;
        for (std::size_t index = 0U; index < tables_.fonts.size(); ++index) {
            if (same_name(tables_.fonts[index].family, name)) return static_cast<std::uint32_t>(index);
        }
    }
    return no_index;
}

// The glyph drawing the characters at byte `at` (SVG 1.1 20.5): the first
// in document order whose unicode the text there begins with, and whose
// arabic-form, orientation and lang fit when it has them; else the
// font's missing-glyph (no_index without one). `used` is how many bytes
// it draws.
// A part's joining outside it, from its paragraph's text (the levels
// walk).
void Walker::join_context(Part& part, const std::string_view paragraph) const noexcept {
    if (part.buffer == no_index || part.buffer + part.bytes > paragraph.size()) return;
    part.join_before = static_cast<std::uint8_t>(joining_before(paragraph, part.buffer, Joining::none));
    part.join_after = static_cast<std::uint8_t>(joining_after(paragraph, part.buffer + part.bytes, Joining::none));
}

// The run the next SVG font runs join within (its part's outside joining
// when it has a part), the piece's byte set per piece.
void Walker::set_join(const std::string_view text, const std::uint32_t part) noexcept {
    join_text_ = text;
    join_offset_ = 0U;
    const bool known = part != no_index && part < tables_.parts.size();
    join_before_ = known ? tables_.parts[part].join_before : std::uint8_t{0U};
    join_after_ = known ? tables_.parts[part].join_after : std::uint8_t{0U};
}

std::uint32_t Walker::svg_glyph(const SvgFont& font, const std::string_view value, const std::size_t at,
                                const TextStyle& text, std::size_t& used) const noexcept {
    std::size_t bytes = 0U;
    const std::uint32_t scalar = first_scalar(value.substr(at), bytes);
    // Within the run the shaped piece belongs to, and past it the joining
    // of the paragraph's neighbouring runs.
    const bool joined = !join_text_.empty() && join_offset_ + value.size() <= join_text_.size();
    const std::uint8_t form =
        joined ? arabic_form_at(join_text_, join_offset_ + at, scalar, bytes, static_cast<Joining>(join_before_),
                                static_cast<Joining>(join_after_))
               : arabic_form_at(value, at, scalar, bytes, Joining::none, Joining::none);
    const std::string_view rest = value.substr(at);
    // The glyphs whose text can begin `rest`: those keyed by its first one,
    // two or three bytes (their whole text) and those whose first four are
    // its first four. Each bucket is in document order, so the first of
    // them in document order that fits is the glyph, as in a walk of all.
    const std::span<const std::uint32_t> order = tables_.glyph_order.subspan(font.first_glyph, font.glyph_count);
    std::array<std::size_t, 4> heads{};
    std::array<std::size_t, 4> ends{};
    const std::size_t prefixes = rest.size() < 4U ? rest.size() : 4U;
    for (std::size_t length = 1U; length <= prefixes; ++length) {
        const std::uint64_t key = glyph_key(rest.substr(0U, length));
        heads[length - 1U] = glyph_bound(tables_.glyphs, order, key, false);
        ends[length - 1U] = glyph_bound(tables_.glyphs, order, key, true);
    }
    while (true) {
        std::size_t bucket = prefixes;
        for (std::size_t at_bucket = 0U; at_bucket < prefixes; ++at_bucket) {
            if (heads[at_bucket] == ends[at_bucket]) continue;
            if (bucket == prefixes || order[heads[at_bucket]] < order[heads[bucket]]) bucket = at_bucket;
        }
        if (bucket == prefixes) break;
        const std::uint32_t index = order[heads[bucket]];
        ++heads[bucket];
        const SvgGlyph& glyph = tables_.glyphs[index];
        if (glyph.unicode.empty() || !rest.starts_with(glyph.unicode)) continue;
        if (glyph.form != 0U && form != 0U && glyph.form != form) continue;
        if (glyph.form > 1U && form == 0U) continue;
        if (glyph.orientation != 0U && (glyph.orientation == 2U) != text.vertical) continue;
        if (!glyph.language.empty() && !language_fits(glyph.language, text.language)) continue;
        used = glyph.unicode.size();
        return index;
    }
    used = bytes == 0U ? 1U : bytes;
    return font.missing;
}

// Whether kern `kern`'s second side (u2 or g2) names `glyph`.
bool Walker::kern_names_right(const SvgFont& font, const std::uint32_t kern, const SvgGlyph& glyph) const noexcept {
    const std::span<const KernKey> keys = tables_.kern_keys.subspan(font.first_right_key, font.right_key_count);
    if (!glyph.unicode.empty() && right_key_found(keys, kern, 0U, glyph.unicode)) return true;
    if (!glyph.name.empty() && right_key_found(keys, kern, 1U, glyph.name)) return true;
    if (glyph.unicode.empty()) return false;
    std::size_t bytes = 0U;
    const std::uint32_t scalar = first_scalar(glyph.unicode, bytes);
    if (bytes != glyph.unicode.size()) return false;
    const std::span<const KernRange> ranges =
        tables_.kern_ranges.subspan(font.first_right_range, font.right_range_count);
    std::size_t low = 0U;
    std::size_t high = ranges.size();
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2U;
        if (ranges[middle].kern < kern) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    for (std::size_t at = low; at < ranges.size() && ranges[at].kern == kern; ++at) {
        if (scalar >= ranges[at].from && scalar <= ranges[at].to) return true;
    }
    return false;
}

// The kerning between two glyphs, in font units (hkern, or vkern in
// vertical text): the first pair that names both, by unicode or name.
float Walker::svg_kerning(const SvgFont& font, const std::uint32_t left, const std::uint32_t right,
                          const bool vertical) const noexcept {
    if (left == no_index || right == no_index) return 0.0F;
    const SvgGlyph& first = tables_.glyphs[left];
    const SvgGlyph& second = tables_.glyphs[right];
    // The kerns whose first side names the left glyph, from the index: its
    // unicode text's entries, its name's, and the u1 ranges that hold it,
    // each in kern order and merged, so the first that names the right
    // glyph on its second side is the first pair, as in a walk of all.
    const std::span<const KernKey> left_keys = tables_.kern_keys.subspan(font.first_left_key, font.left_key_count);
    const std::span<const KernRange> left_ranges =
        tables_.kern_ranges.subspan(font.first_left_range, font.left_range_count);
    std::size_t text_at = first.unicode.empty() ? 0U : key_bound(left_keys, 0U, first.unicode, false);
    const std::size_t text_end = first.unicode.empty() ? 0U : key_bound(left_keys, 0U, first.unicode, true);
    std::size_t name_at = first.name.empty() ? 0U : key_bound(left_keys, 1U, first.name, false);
    const std::size_t name_end = first.name.empty() ? 0U : key_bound(left_keys, 1U, first.name, true);
    std::size_t bytes = 0U;
    const std::uint32_t scalar = first.unicode.empty() ? 0U : first_scalar(first.unicode, bytes);
    const bool single = !first.unicode.empty() && bytes == first.unicode.size();
    std::size_t range_at = 0U;
    while (true) {
        while (range_at < left_ranges.size() &&
               !(single && scalar >= left_ranges[range_at].from && scalar <= left_ranges[range_at].to)) {
            ++range_at;
        }
        std::uint32_t kern = no_index;
        if (text_at < text_end) kern = left_keys[text_at].kern;
        if (name_at < name_end && left_keys[name_at].kern < kern) kern = left_keys[name_at].kern;
        if (range_at < left_ranges.size() && left_ranges[range_at].kern < kern) kern = left_ranges[range_at].kern;
        if (kern == no_index) break;
        if (text_at < text_end && left_keys[text_at].kern == kern) ++text_at;
        if (name_at < name_end && left_keys[name_at].kern == kern) ++name_at;
        if (range_at < left_ranges.size() && left_ranges[range_at].kern == kern) ++range_at;
        const SvgKern& pair = tables_.kerns[kern];
        if (pair.vertical != vertical) continue;
        if (kern_names_right(font, kern, second)) return pair.k;
    }
    return 0.0F;
}

namespace {

// A glyph's turn in degrees, clockwise, as the provider turns its glyphs:
// glyph-orientation-horizontal on a horizontal line; on a vertical one
// glyph-orientation-vertical, or for auto upright for full-width and
// ideographic characters and turned 90 degrees for the rest.
int glyph_turn(const TextStyle& text, const std::uint32_t scalar) noexcept {
    if (!text.vertical) return text.horizontal_orientation;
    if (text.vertical_orientation >= 0) return text.vertical_orientation;
    const bool wide = (scalar >= 0x1100U && scalar <= 0x115FU) || (scalar >= 0x2E80U && scalar <= 0xA4CFU) ||
                      (scalar >= 0xAC00U && scalar <= 0xD7A3U) || (scalar >= 0xF900U && scalar <= 0xFAFFU) ||
                      (scalar >= 0xFE30U && scalar <= 0xFE4FU) || (scalar >= 0xFF00U && scalar <= 0xFF60U) ||
                      (scalar >= 0xFFE0U && scalar <= 0xFFE6U) || (scalar >= 0x20000U && scalar <= 0x3FFFDU);
    return wide ? 0 : 90;
}

} // namespace

// The point and unit direction at `distance` along a textPath run's path
// (TextStyle::path under its path_map), each curve as 16 chords, and the
// path's length. False when the distance is off the path.
bool Walker::path_point(const TextStyle& text, const double distance, Point& point, Point& tangent,
                        double& length) noexcept {
    length = 0.0;
    const stxlib::MutableView<stxlib::path_data::Verb> verbs(tables_.scratch_verbs.data(), tables_.scratch_verbs.size());
    const stxlib::MutableView<stxlib::path_data::Point> points(tables_.scratch_points.data(),
                                                             tables_.scratch_points.size());
    const stxlib::path_data::Result read =
        stxlib::path_data::read(stxlib::View<char>(text.path.data(), text.path.size()), verbs, points);
    if (read.problem == stxlib::path_data::Problem::storage_exceeded || read.verb_count == 0U) return false;
    const Map& map = text.path_map;
    std::array<double, 8> mapped{};
    double x = 0.0;
    double y = 0.0;
    double start_x = 0.0;
    double start_y = 0.0;
    std::size_t used = 0U;
    bool found = false;
    for (std::size_t index = 0U; index < read.verb_count; ++index) {
        const stxlib::path_data::Verb verb = tables_.scratch_verbs[index];
        const std::size_t taken = stxlib::path_data::points_of(verb);
        if (used + taken > read.point_count || taken > 3U) break;
        for (std::size_t at = 0U; at < taken; ++at) {
            const double px = static_cast<double>(tables_.scratch_points[used + at].x);
            const double py = static_cast<double>(tables_.scratch_points[used + at].y);
            mapped[at * 2U] = static_cast<double>(map.a) * px + static_cast<double>(map.c) * py +
                              static_cast<double>(map.e);
            mapped[at * 2U + 1U] = static_cast<double>(map.b) * px + static_cast<double>(map.d) * py +
                                   static_cast<double>(map.f);
        }
        used += taken;
        if (verb == stxlib::path_data::Verb::move) {
            x = mapped[0];
            y = mapped[1];
            start_x = x;
            start_y = y;
            continue;
        }
        const bool curve = verb == stxlib::path_data::Verb::quadratic || verb == stxlib::path_data::Verb::cubic;
        const int steps = curve ? 16 : 1;
        for (int step = 1; step <= steps; ++step) {
            const double t = static_cast<double>(step) / static_cast<double>(steps);
            const double u = 1.0 - t;
            double next_x = start_x;
            double next_y = start_y;
            if (verb == stxlib::path_data::Verb::line) {
                next_x = mapped[0];
                next_y = mapped[1];
            } else if (verb == stxlib::path_data::Verb::quadratic) {
                next_x = u * u * x + 2.0 * u * t * mapped[0] + t * t * mapped[2];
                next_y = u * u * y + 2.0 * u * t * mapped[1] + t * t * mapped[3];
            } else if (verb == stxlib::path_data::Verb::cubic) {
                next_x = u * u * u * x + 3.0 * u * u * t * mapped[0] + 3.0 * u * t * t * mapped[2] +
                         t * t * t * mapped[4];
                next_y = u * u * u * y + 3.0 * u * u * t * mapped[1] + 3.0 * u * t * t * mapped[3] +
                         t * t * t * mapped[5];
            }
            const double dx = next_x - x;
            const double dy = next_y - y;
            const double chord = std::sqrt(dx * dx + dy * dy);
            if (!found && chord > 0.0 && distance >= length && distance <= length + chord) {
                const double share = (distance - length) / chord;
                point = Point{static_cast<float>(x + dx * share), static_cast<float>(y + dy * share)};
                tangent = Point{static_cast<float>(dx / chord), static_cast<float>(dy / chord)};
                found = true;
            }
            length += chord;
            x = next_x;
            y = next_y;
        }
    }
    return found;
}

// An SVG font run (SVG 1.1 20): each glyph's advance along the line
// (horiz-adv-x, or vert-adv-y in vertical text or for a glyph turned
// across a horizontal line) in user units, kerning, letter- and
// word-spacing, the positions of its first character and the glyph scale;
// right to left, the glyphs from the right edge (`total`). With `frame`,
// each glyph is drawn under `map`: at its origin (upright, or by its
// vertical origin in vertical text), or turned about its em box's centre
// (glyph orientations), or on a textPath at its distance along the path,
// facing the path's direction.
bool Walker::svg_font_run(const std::string_view value, const TextStyle& text, TextOutline& outline,
                          const WalkFrame* const frame, const Map& map, const float total) noexcept {
    const SvgFont& font = tables_.fonts[run_font_];
    const float em = text.size / font.units;
    if (!std::isfinite(em) || !(em > 0.0F)) return false;
    const bool curved = !text.path.empty();
    const float stretch = text.vertical ? 1.0F : text.scale;
    const float shift = -text.baseline_shift;
    double path_start = 0.0;
    if (curved && frame != nullptr) {
        Point unused_point{};
        Point unused_tangent{};
        double path_length = 0.0;
        static_cast<void>(path_point(text, -1.0, unused_point, unused_tangent, path_length));
        path_start = static_cast<double>(text.start_offset) * (text.offset_fraction ? path_length : 1.0) +
                     static_cast<double>(text.path_advance);
    }
    float advance = 0.0F;
    float across = 0.0F;
    float rotation = 0.0F;
    std::uint32_t previous = no_index;
    std::uint32_t character = 0U;
    std::size_t at = 0U;
    while (at < value.size()) {
        std::size_t used = 0U;
        const std::uint32_t glyph = svg_glyph(font, value, at, text, used);
        if (character < text.positions.size()) {
            const TextPosition& moved = text.positions[character];
            advance += text.vertical ? moved.y : moved.x;
            across += text.vertical ? moved.x : moved.y;
            if (moved.rotated) rotation = moved.rotation;
        }
        if (text.kerning) advance -= svg_kerning(font, previous, glyph, text.vertical) * em * stretch;
        float width = 0.0F;
        if (glyph != no_index) {
            const SvgGlyph& entry = tables_.glyphs[glyph];
            std::size_t scalar_bytes = 0U;
            const int turn = glyph_turn(text, first_scalar(value.substr(at), scalar_bytes));
            const bool sideways = turn == 90 || turn == 270;
            width = ((text.vertical != sideways) ? entry.vertical_advance : entry.horizontal_advance) * em * stretch;
            if (frame != nullptr) {
                GlyphPlace place{};
                place.along = em * stretch;
                place.em = em;
                const float along = text.rtl ? total - advance - width : advance;
                double angle = static_cast<double>(rotation);
                bool shown = true;
                if (!curved && turn == 0) {
                    place.x = text.vertical ? across + text.baseline_shift : along;
                    place.y = text.vertical ? along : across + shift;
                    place.origin_x = text.vertical ? entry.vertical_origin_x : 0.0F;
                    place.origin_y = text.vertical ? entry.vertical_origin_y : 0.0F;
                } else {
                    // About the em box's centre.
                    place.origin_x = entry.horizontal_advance * 0.5F;
                    place.origin_y = (font.ascent - font.descent) * 0.5F;
                    const float lift = place.origin_y * em;
                    angle += static_cast<double>(turn);
                    if (curved) {
                        Point on{};
                        Point tangent{};
                        double length = 0.0;
                        shown = path_point(text, path_start + static_cast<double>(along + width * 0.5F), on, tangent,
                                           length);
                        const float offset = text.vertical ? across + text.baseline_shift : across + shift - lift;
                        const float normal_x = text.vertical ? tangent.y : -tangent.y;
                        const float normal_y = text.vertical ? -tangent.x : tangent.x;
                        place.x = on.x + normal_x * offset;
                        place.y = on.y + normal_y * offset;
                        const double heading = std::atan2(static_cast<double>(tangent.y), static_cast<double>(tangent.x)) *
                                               180.0 / 3.14159265358979323846;
                        angle += heading - (text.vertical ? 90.0 : 0.0);
                    } else if (text.vertical) {
                        place.x = across + text.baseline_shift;
                        place.y = along + width * 0.5F;
                    } else {
                        place.x = along + width * 0.5F;
                        place.y = across + shift - lift;
                    }
                }
                const double radians = angle * 3.14159265358979323846 / 180.0;
                place.cosine = static_cast<float>(std::cos(radians));
                place.sine = static_cast<float>(std::sin(radians));
                if (shown) draw_svg_glyph(*frame, entry, place, map);
            }
        }
        advance += width + text.spacing;
        if (value[at] == ' ') advance += text.word_spacing;
        previous = glyph;
        // The glyph's characters, each counted for the positions.
        const std::size_t next = at + used;
        while (at < next) {
            at = next_character(value, at);
            ++character;
        }
    }
    outline = TextOutline{};
    outline.advance = advance;
    outline.rise = across;
    outline.ascent = font.ascent * em;
    outline.descent = font.descent * em;
    std::size_t lines = 0U;
    const std::array<std::uint8_t, 3> bits{text_underline, text_overline, text_line_through};
    const std::array<float, 3> heights{font.underline_position, font.overline_position, font.strike_position};
    const std::array<float, 3> thicknesses{font.underline_thickness, font.overline_thickness, font.strike_thickness};
    for (std::size_t index = 0U; index < bits.size(); ++index) {
        if ((text.decoration & bits[index]) == 0U || text.vertical || curved) continue;
        const float middle = shift - heights[index] * em;
        const float half = thicknesses[index] * em * 0.5F;
        font_lines_[lines] = Box{0.0F, middle - half, advance, middle + half};
        ++lines;
    }
    outline.lines = std::span<const Box>(font_lines_.data(), lines);
    return std::isfinite(advance) && std::isfinite(across);
}

// One SVG font glyph as a path: its d in font units (y up) about its
// origin, placed by `place`.
void Walker::draw_svg_glyph(const WalkFrame& frame, const SvgGlyph& glyph, const GlyphPlace& place,
                            const Map& map) noexcept {
    const std::string_view data = nodes_.attribute(glyph.node, "d");
    if (data.empty() || !frame.selected || !frame.style.in.visible) return;
    const stxlib::MutableView<stxlib::path_data::Verb> verbs(tables_.scratch_verbs.data(), tables_.scratch_verbs.size());
    const stxlib::MutableView<stxlib::path_data::Point> points(tables_.scratch_points.data(),
                                                             tables_.scratch_points.size());
    const stxlib::path_data::Result read =
        stxlib::path_data::read(stxlib::View<char>(data.data(), data.size()), verbs, points);
    if (read.problem == stxlib::path_data::Problem::storage_exceeded) {
        fail(ReadError::internal);
        return;
    }
    if (!read.succeeded()) skip(Skipped::invalid_path);
    if (read.verb_count < 2U) return;
    const std::uint32_t verb_count = static_cast<std::uint32_t>(read.verb_count);
    const std::uint32_t point_count = static_cast<std::uint32_t>(read.point_count);
    const std::uint32_t first = reserve(Table::verbs, verb_count);
    const std::uint32_t start = reserve(Table::points, point_count);
    if (error_ != ReadError::none) return;
    Box box{};
    for (std::uint32_t index = 0U; index < point_count; ++index) {
        const stxlib::path_data::Point& source = tables_.scratch_points[index];
        const float u = (static_cast<float>(source.x) - place.origin_x) * place.along;
        const float v = (place.origin_y - static_cast<float>(source.y)) * place.em;
        const Point point{place.x + place.cosine * u - place.sine * v, place.y + place.sine * u + place.cosine * v};
        box = union_box(box, Box{point.x, point.y, point.x, point.y});
        if (!counting_) *record_at<Point>(Table::points, start + index) = point;
    }
    if (!counting_) {
        for (std::uint32_t index = 0U; index < verb_count; ++index) {
            *record_at<Verb>(Table::verbs, first + index) = static_cast<Verb>(tables_.scratch_verbs[index]);
        }
    }
    PathEntry path{};
    finish_path(path, first, verb_count, start, point_count, box);
    const Style run = text_paint(frame);
    have_last_map_ = false;
    draw_shape(frame.node, Tag::text, run, map, &path);
    have_last_map_ = false;
}

// A text run's paint: the element's inherited style (the enclosing
// container has applied opacity, clip and mask).
Style Walker::text_paint(const WalkFrame& frame) const noexcept {
    Style run = inherit_from(frame.style);
    run.own.non_scaling = frame.style.own.non_scaling;
    return run;
}

// A textArea's run, cut into its segments: each space alone, and the
// text between up to each line-break opportunity (stxlib::textlayout,
// UAX #14). A run's last word may continue into the next run.
void Walker::area_run(const std::string_view value, const WalkFrame& frame) noexcept {
    if (value.size() > tables_.breaks.size()) {
        fail(ReadError::internal);
        return;
    }
    const stxlib::OperationResult<stxlib::TextView> validated = stxlib::validate_utf8(value.data(), value.size());
    const stxlib::TextView* const view = validated.value();
    if (view == nullptr) {
        skip(Skipped::invalid_value);
        skip(Skipped::text);
        return;
    }
    const stxlib::MutableView<stxlib::textlayout::LineBreak> breaks(tables_.breaks.data(), value.size());
    if (stxlib::textlayout::find_line_breaks(breaks, *view).failed()) {
        skip(Skipped::text);
        return;
    }
    std::size_t start = 0U;
    while (start < value.size() && error_ == ReadError::none) {
        const bool space = value[start] == ' ';
        std::size_t end = start + 1U;
        bool opportunity = space;
        if (!space) {
            while (end < value.size() && value[end] != ' ' &&
                   breaks[end - 1U] != stxlib::textlayout::LineBreak::allowed &&
                   breaks[end - 1U] != stxlib::textlayout::LineBreak::mandatory) {
                ++end;
            }
            opportunity = end < value.size() && value[end] != ' ';
        }
        std::uint8_t flags = space ? segment_space : static_cast<std::uint8_t>(0U);
        if (opportunity) flags = static_cast<std::uint8_t>(flags | segment_break);
        area_segment(value.substr(start, end - start), frame, flags);
        start = end;
    }
}

// One segment: measured in the widths walk, outlined at its place after;
// its pieces of one bidi level each at its visual place on the line.
void Walker::area_segment(const std::string_view piece_text, const WalkFrame& frame,
                          const std::uint8_t flags) noexcept {
    if (segments_ >= tables_.segments.size()) {
        fail(ReadError::draws_exceeded);
        return;
    }
    Segment& segment = tables_.segments[segments_];
    ++segments_;
    const std::uint32_t part = parts_ < tables_.parts.size() ? static_cast<std::uint32_t>(parts_) : no_index;
    ++parts_;
    if (pass_ == Pass::levels) {
        collect_part(part, piece_text, character_count(piece_text));
        return;
    }
    if (pass_ == Pass::lengths) return;
    set_join(piece_text, part);
    TextStyle base = run_style(frame);
    base.vertical = text_vertical_;
    const bool ordered = part != no_index && tables_.parts[part].pieces != 0U;
    if (pass_ == Pass::widths) {
        segment = Segment{};
        segment.flags = flags;
        segment.part = ordered ? part : no_index;
    }
    if (!(base.size > 0.0F)) return;
    if (pass_ != Pass::widths && (segment.flags & segment_shown) == 0U) return;
    const std::uint32_t count = ordered ? tables_.parts[part].pieces : 1U;
    for (std::uint32_t index = 0U; index < count && error_ == ReadError::none; ++index) {
        TextStyle text = base;
        std::string_view value = piece_text;
        Piece* piece = nullptr;
        if (ordered) {
            piece = &tables_.pieces[tables_.parts[part].first_piece + index];
            value = piece_text.substr((*piece).byte, (*piece).bytes);
            join_offset_ = (*piece).byte;
            text.rtl = ((*piece).level & 1U) != 0U;
            text.ordered = true;
        }
        TextOutline outline{};
        if (!shape_run(value, text, outline)) {
            skip(Skipped::text);
            return;
        }
        if (pass_ == Pass::widths) {
            if (piece != nullptr) (*piece).width = outline.advance;
            segment.width += outline.advance;
            if (std::isfinite(outline.ascent)) segment.ascent = std::max(segment.ascent, outline.ascent);
            if (std::isfinite(outline.descent)) segment.descent = std::max(segment.descent, outline.descent);
            continue;
        }
        if (!frame.selected || !frame.style.in.visible) continue;
        const bool along_y = piece != nullptr && text_vertical_;
        const float x = piece != nullptr && !along_y ? (*piece).offset : segment.x;
        const float y = along_y ? (*piece).offset : segment.y;
        draw_run(frame, outline, multiply(frame.map, translation(x, y)), value, text);
    }
}

// A tbreak: a forced line end, with the line height of its parent's font.
void Walker::area_break(const WalkFrame& parent) noexcept {
    if (segments_ >= tables_.segments.size()) {
        fail(ReadError::draws_exceeded);
        return;
    }
    Segment& segment = tables_.segments[segments_];
    ++segments_;
    if (pass_ != Pass::widths) return;
    segment = Segment{};
    segment.flags = segment_forced;
    TextStyle text = run_style(parent);
    text.vertical = text_vertical_;
    TextOutline outline{};
    if (text.size > 0.0F && (*options_.text).outline(std::string_view(), text, outline) &&
        std::isfinite(outline.ascent) && std::isfinite(outline.descent)) {
        segment.ascent = outline.ascent;
        segment.descent = outline.descent;
    }
}

// A textArea closes (widths walk): its segments go on lines greedily, a
// word group (segments with no break opportunity between) on the current
// line while it fits the width, the spaces before it only when it does;
// then each line's baseline follows from its ascent and the line
// increment, lines past the height are not shown, and text-align and
// display-align place the lines in the box.
void Walker::finish_area(const WalkFrame& area) noexcept {
    if (pass_ != Pass::widths || error_ != ReadError::none) return;
    const std::uint32_t first = area.first_segment;
    const std::uint32_t end = static_cast<std::uint32_t>(segments_);
    const bool vertical = area.style.in.text.vertical;
    // The room along a line.
    const float width = vertical ? area.area_height : area.area_width;
    std::uint32_t line = 0U;
    float x = 0.0F;
    bool any = false;
    std::uint32_t spaces = first;
    std::uint32_t at = first;
    while (at < end) {
        Segment& segment = tables_.segments[at];
        segment.line = line;
        if ((segment.flags & segment_forced) != 0U) {
            ++line;
            x = 0.0F;
            any = false;
            ++at;
            spaces = at;
            continue;
        }
        if ((segment.flags & segment_space) != 0U) {
            ++at;
            if (!any) spaces = at;
            continue;
        }
        std::uint32_t after = at;
        float word = 0.0F;
        while (after < end && (tables_.segments[after].flags & (segment_space | segment_forced)) == 0U) {
            word += tables_.segments[after].width;
            const bool opportunity = (tables_.segments[after].flags & segment_break) != 0U;
            ++after;
            if (opportunity) break;
        }
        float gap = 0.0F;
        for (std::uint32_t index = spaces; index < at; ++index) gap += tables_.segments[index].width;
        if (any && width > 0.0F && x + gap + word > width) {
            ++line;
            x = 0.0F;
            spaces = at;
        }
        for (std::uint32_t index = spaces; index < after; ++index) {
            Segment& placed = tables_.segments[index];
            placed.line = line;
            placed.x = x;
            placed.flags = static_cast<std::uint8_t>(placed.flags | segment_shown);
            x += placed.width;
        }
        any = true;
        at = after;
        spaces = after;
    }
    // Lines go down a horizontal textArea; in a vertical one (writing-mode
    // tb) they are columns from its right edge, the em centred on each.
    float baseline = 0.0F;
    float bottom = 0.0F;
    float previous_descent = 0.0F;
    bool first_line = true;
    bool fits = true;
    const float block_room = vertical ? area.area_width : area.area_height;
    const float block_edge = area.area_x + area.area_width;
    at = first;
    while (at < end) {
        const std::uint32_t current = tables_.segments[at].line;
        std::uint32_t stop = at;
        float ascent = 0.0F;
        float descent = 0.0F;
        float right = 0.0F;
        while (stop < end && tables_.segments[stop].line == current) {
            const Segment& segment = tables_.segments[stop];
            if ((segment.flags & (segment_shown | segment_forced)) != 0U) {
                ascent = std::max(ascent, segment.ascent);
                descent = std::max(descent, segment.descent);
            }
            if ((segment.flags & segment_shown) != 0U) right = std::max(right, segment.x + segment.width);
            ++stop;
        }
        if (vertical) {
            const float half = (ascent + descent) * 0.5F;
            ascent = half;
            descent = half;
        }
        const float increment = area.style.in.line_increment;
        baseline = first_line ? ascent : baseline + (increment > 0.0F ? increment : previous_descent + ascent);
        first_line = false;
        previous_descent = descent;
        fits = fits && (!(block_room > 0.0F) || baseline + descent <= block_room + 0.001F);
        const float free = width > 0.0F ? width - right : -right;
        // Right to left, start is the right edge.
        const float align = area.style.in.text.rtl ? 1.0F - area.style.in.text_align : area.style.in.text_align;
        const float start = (vertical ? area.area_y : area.area_x) + align * free;
        std::size_t ordered = 0U;
        for (std::uint32_t index = at; index < stop; ++index) {
            Segment& segment = tables_.segments[index];
            if (!fits) segment.flags = static_cast<std::uint8_t>(segment.flags & ~segment_shown);
            const float along = segment.x + start;
            segment.x = vertical ? block_edge - baseline : along;
            segment.y = vertical ? along : area.area_y + baseline;
            if ((segment.flags & segment_shown) == 0U || segment.part == no_index) continue;
            const Part& part = tables_.parts[segment.part];
            for (std::uint32_t piece = 0U; piece < part.pieces && ordered < tables_.order.size(); ++piece) {
                tables_.order[ordered] = part.first_piece + piece;
                ++ordered;
            }
        }
        // The line's pieces in visual order (UAX #9 L2), from its start.
        visual_order(ordered, start);
        if (fits) bottom = baseline + descent;
        at = stop;
    }
    if (block_room > 0.0F && area.style.in.display_align > 0.0F) {
        const float shift = (block_room - bottom) * area.style.in.display_align;
        for (std::uint32_t index = first; index < end; ++index) {
            Segment& segment = tables_.segments[index];
            if (vertical) {
                segment.x -= shift;
            } else {
                segment.y += shift;
            }
        }
    }
}

// A run's outline and its decoration lines, drawn with its style.
void Walker::draw_outline(const WalkFrame& frame, const TextOutline& outline, const Map& map) noexcept {
    // The enclosing container has already applied opacity, clip and mask.
    Style run = inherit_from(frame.style);
    run.own.non_scaling = frame.style.own.non_scaling;
    if (!outline.verbs.empty()) {
        if (outline.verbs.size() > limits_.verbs || outline.points.size() > limits_.points) {
            fail(outline.verbs.size() > limits_.verbs ? ReadError::verbs_exceeded : ReadError::points_exceeded);
            return;
        }
        const std::uint32_t verbs = static_cast<std::uint32_t>(outline.verbs.size());
        const std::uint32_t points = static_cast<std::uint32_t>(outline.points.size());
        const std::uint32_t first = reserve(Table::verbs, verbs);
        const std::uint32_t start = reserve(Table::points, points);
        if (error_ != ReadError::none) return;
        put_verbs(first, outline.verbs);
        put_points(start, outline.points);
        PathEntry path{};
        finish_path(path, first, verbs, start, points, box_of(outline.points));
        // The writing walk can translate a run onto an adjacent run's map.
        // Keep the count deterministic even when their maps become identical.
        have_last_map_ = false;
        draw_shape(frame.node, Tag::text, run, map, &path);
        have_last_map_ = false;
    }
    if (outline.lines.empty() || error_ != ReadError::none) return;
    constexpr std::size_t line_limit = 4096U;
    if (outline.lines.size() > line_limit) {
        skip(Skipped::text);
        return;
    }
    const std::uint32_t lines = static_cast<std::uint32_t>(outline.lines.size());
    const std::uint32_t first = reserve(Table::verbs, lines * 5U);
    const std::uint32_t start = reserve(Table::points, lines * 4U);
    if (error_ != ReadError::none) return;
    Box box{};
    for (std::uint32_t index = 0U; index < lines; ++index) {
        const Box& line = outline.lines[index];
        const std::array<Verb, 5> verbs{Verb::move, Verb::line, Verb::line, Verb::line, Verb::close};
        const std::array<Point, 4> points{Point{line.left, line.top}, Point{line.right, line.top},
                                          Point{line.right, line.bottom}, Point{line.left, line.bottom}};
        put_verbs(first + index * 5U, verbs);
        put_points(start + index * 4U, points);
        box = union_box(box, box_of(points));
    }
    PathEntry path{};
    finish_path(path, first, lines * 5U, start, lines * 4U, box);
    have_last_map_ = false;
    draw_shape(frame.node, Tag::text, run, map, &path);
    have_last_map_ = false;
}

void Walker::draw_shape(const std::uint32_t node, const Tag tag, const Style& style, const Map& map,
                        const PathEntry* const text_path) noexcept {
    if (!style.in.visible) return;
    if (style.own.markers) skip(Skipped::marker);
    if (style.own.filtered) skip(Skipped::filter);
    if (style.own.blended) skip(Skipped::blend_mode);
    const WalkFrame& parent = tables_.frames[top_ - 1U];
    const float width = parent.viewport_width;
    const float height = parent.viewport_height;
    const PathEntry* const path = text_path ? text_path : path_for(node, tag, width, height);
    if (path == nullptr) return;
    const bool fill_on = tag != Tag::line && style.in.fill.kind != PaintSpecKind::none && style.in.fill_opacity > 0.0F;
    const float stroke_width = resolved(style.in.stroke_width, Axis::diagonal, width, height);
    const bool stroke_on = style.in.stroke.kind != PaintSpecKind::none && stroke_width > 0.0F &&
                           style.in.stroke_opacity > 0.0F;
    if ((!fill_on && !stroke_on) || !(style.own.opacity > 0.0F)) return;
    const Box path_box = (*path).box;
    const std::uint32_t path_index = (*path).path;
    std::uint32_t clip = no_index;
    if (!style.own.clip_path.empty()) clip = clip_for(style.own.clip_path, map, path_box, true, 0U, width, height);
    PendingMask mask{};
    if (!style.own.mask.empty()) mask = mask_for(style.own.mask, map, path_box, true, width, height);
    const std::uint32_t map_at = map_index(map);
    const std::uint32_t label = label_for(node);
    if (error_ != ReadError::none) return;
    float opacity = style.own.opacity;
    // A mask weights the shape's layer: the shape is drawn in a group.
    const bool group = (opacity < 1.0F && fill_on && stroke_on) || mask.record != no_index;
    if (group) {
        if (!open_group(opacity, clip, label, mask.record)) return;
        opacity = 1.0F;
        clip = no_index;
    }
    const Box user_box = apply(map, path_box);
    if (fill_on) {
        std::uint32_t paint = no_index;
        if (paint_for(style.in.fill, style, path_box, width, height, paint)) {
            Draw draw{};
            draw.kind = DrawKind::fill;
            draw.rule = style.in.fill_rule;
            draw.path = path_index;
            draw.paint = paint;
            draw.map = map_at;
            draw.clip = clip;
            draw.label = label;
            draw.opacity = opacity * style.in.fill_opacity;
            draw.box = user_box;
            (void)append_draw(draw);
        }
    }
    if (stroke_on && error_ == ReadError::none) {
        std::uint32_t paint = no_index;
        if (paint_for(style.in.stroke, style, path_box, width, height, paint)) {
            Draw draw{};
            draw.kind = DrawKind::stroke;
            draw.path = path_index;
            draw.paint = paint;
            draw.stroke = stroke_for(style, width, height);
            draw.map = map_at;
            draw.clip = clip;
            draw.label = label;
            draw.opacity = opacity * style.in.stroke_opacity;
            float reach = stroke_width * 0.5F * (style.in.join == LineJoin::miter ? style.in.miter_limit : 1.5F);
            reach = style.own.non_scaling ? reach : reach * map_scale(map);
            draw.box = widened(user_box, reach);
            (void)append_draw(draw);
        }
    }
    if (group) close_group();
    if (mask.record != no_index && error_ == ReadError::none) {
        static_cast<void>(begin_mask_content(mask, parent));
    }
}

void Walker::visit(const std::uint32_t node) noexcept {
    WalkFrame& parent = tables_.frames[top_ - 1U];
    if (!nodes_.element(node)) {
        if (parent.text_content) { text_node(node, parent); }
        return;
    }
    const Tag tag = tables_.tags[node];
    // Outside a selection, beside it: not walked. Text content (the pen's
    // advance) and a switch's children (which child is taken) are walked
    // as the whole document walks them.
    if (selected_ != no_index && !parent.selected && mask_depth_ == 0U && !parent.text_content &&
        !parent.switch_group && !leads_to_selection(node, tag)) {
        return;
    }
    ++visits_;
    if (visits_ > limits_.visits) {
        fail(ReadError::visits_exceeded);
        return;
    }
    switch (tag) {
    case Tag::defs:
    case Tag::linear_gradient:
    case Tag::radial_gradient:
    case Tag::stop:
    case Tag::clip_path:
    case Tag::solid_color:
    case Tag::style:
    case Tag::quiet:
    case Tag::text_node: return;
    case Tag::symbol:
        if (parent.kind != FrameKind::use) return;
        break;
    case Tag::text: {
        // text and textArea begin text content; tspan continues it, as
        // textPath does outside a textArea and tbreak inside one.
        const TextKind kind = text_kind(nodes_.name(node));
        const WalkFrame* const area = parent.text_content ? text_holder(true) : nullptr;
        const bool begins = !parent.text_content && (kind == TextKind::text || kind == TextKind::text_area);
        const bool continues = parent.text_content &&
                               (kind == TextKind::tspan || (kind == TextKind::text_path && area == nullptr &&
                                                            parent.text_path == no_index) ||
                                (kind == TextKind::tbreak && area != nullptr));
        if (options_.text == nullptr || (!begins && !continues)) {
            skip(Skipped::text);
            return;
        }
        if (kind == TextKind::tbreak) {
            area_break(parent);
            return;
        }
        break;
    }
    case Tag::image: skip(Skipped::image); return;
    case Tag::pattern:
    case Tag::marker:
    case Tag::mask:
    case Tag::filter: return;
    case Tag::foreign_object: skip(Skipped::foreign_object); return;
    case Tag::animation: skip(Skipped::animation); return;
    case Tag::script: skip(Skipped::script); return;
    case Tag::unknown: skip(Skipped::unknown_element); return;
    default: break;
    }
    if (parent.switch_group) {
        // The first child whose conditions hold; requiredExtensions name
        // nothing this reader has.
        bool has_extensions = false;
        const std::string_view extensions = nodes_.attribute(node, "requiredExtensions", has_extensions);
        if (has_extensions && !trimmed(extensions).empty()) return;
        parent.switch_taken = true;
    }
    Style style{};
    compute_style(node, parent.style, style);
    if (!style.own.displayed) return;
    const Map map = tag == Tag::svg || tag == Tag::symbol ? parent.map
                                                         : multiply(parent.map, transform_of(node, "transform"));
    switch (tag) {
    case Tag::text:
    case Tag::g:
    case Tag::anchor:
    case Tag::switch_group: {
        const float width = parent.viewport_width;
        const float height = parent.viewport_height;
        const std::uint32_t use_depth = parent.use_depth;
        WalkFrame* const frame = push_frame();
        if (frame == nullptr) return;
        if (!open_container(node, style, map, width, height, nodes_.first_child(node), *frame)) {
            --top_;
            return;
        }
        (*frame).text_content = tag == Tag::text || (tag == Tag::anchor && parent.text_content);
        if ((*frame).text_content) {
            open_text(node, tag == Tag::text ? text_kind(nodes_.name(node)) : TextKind::none, parent, *frame);
        }
        (*frame).switch_group = tag == Tag::switch_group;
        (*frame).use_depth = use_depth;
        return;
    }
    case Tag::svg:
    case Tag::symbol: visit_viewport(node, tag, style, map); return;
    case Tag::use: visit_use(node, style, map); return;
    default: break;
    }
    if (is_shape(tag) && (parent.selected || node == selected_ || mask_depth_ != 0U)) {
        draw_shape(node, tag, style, map);
    }
}

bool Walker::read_root() noexcept {
    const std::uint32_t root = 0U;
    WalkFrame* const frame = push_frame();
    if (frame == nullptr) return false;
    Style style{};
    compute_style(root, Style{}, style);
    bool has_view_box = false;
    const std::string_view view_box_text = nodes_.attribute(root, "viewBox", has_view_box);
    Box view_box{};
    if (has_view_box && parse_view_box(view_box_text, view_box)) {
        frame_.has_view_box = 1U;
        frame_.view_box = view_box;
    } else if (has_view_box) {
        skip(Skipped::invalid_value);
    }
    Align align = Align::x_mid_y_mid;
    bool slice = false;
    bool has_aspect = false;
    const std::string_view aspect = nodes_.attribute(root, "preserveAspectRatio", has_aspect);
    if (has_aspect && !parse_aspect(aspect, align, slice)) skip(Skipped::invalid_value);
    frame_.align = align;
    frame_.slice = slice ? 1U : 0U;
    const float box_width = frame_.has_view_box != 0U ? view_box.right - view_box.left : 100.0F;
    const float box_height = frame_.has_view_box != 0U ? view_box.bottom - view_box.top : 100.0F;
    // The intrinsic size: width and height in absolute units; a
    // percentage or nothing takes the viewBox's size.
    float width = box_width;
    float height = box_height;
    Length length_value{};
    bool has_width = false;
    bool has_height = false;
    const std::string_view width_text = nodes_.attribute(root, "width", has_width);
    const std::string_view height_text = nodes_.attribute(root, "height", has_height);
    if (has_width && parse_length(width_text, length_value) && length_value.unit != Unit::percent) {
        width = resolved(length_value, Axis::x, box_width, box_height);
    }
    if (has_height && parse_length(height_text, length_value) && length_value.unit != Unit::percent) {
        height = resolved(length_value, Axis::y, box_width, box_height);
    }
    frame_.width = width > 0.0F ? width : 0.0F;
    frame_.height = height > 0.0F ? height : 0.0F;
    const float viewport_width = frame_.has_view_box != 0U ? box_width : frame_.width;
    const float viewport_height = frame_.has_view_box != 0U ? box_height : frame_.height;
    if (!open_container(root, style, Map{}, viewport_width, viewport_height, nodes_.first_child(root), *frame)) {
        --top_;
        return false;
    }
    return true;
}

// Whether CSS text or an attribute name sets a property bidi needs.
bool mentions_bidi(const std::string_view text) noexcept {
    const bool mentioned = text.find("direction") != std::string_view::npos ||
                           text.find("unicode-bidi") != std::string_view::npos ||
                           text.find("writing-mode") != std::string_view::npos;
    return mentioned;
}

FontPart font_part(std::string_view name) noexcept {
    if (name.substr(0U, 4U) == "svg:") name = name.substr(4U);
    FontPart part = FontPart::none;
    if (name == "font") {
        part = FontPart::font;
    } else if (name == "glyph" || name == "missing-glyph") {
        part = FontPart::glyph;
    } else if (name == "hkern" || name == "vkern") {
        part = FontPart::kern;
    }
    return part;
}

namespace {

float font_number(const Nodes& nodes, const std::uint32_t node, const std::string_view name,
                  const float fallback) noexcept {
    bool found = false;
    const std::string_view text = trimmed(nodes.attribute(node, name, found));
    double value = 0.0;
    if (!found || !parse_number(text, value) || !std::isfinite(value) || std::abs(value) > 1.0e7) return fallback;
    return static_cast<float>(value);
}

std::uint8_t arabic_form(const std::string_view value) noexcept {
    const std::string_view form = trimmed(value);
    const unsigned int code = form == "isolated" ? 1U : form == "initial" ? 2U : form == "medial" ? 3U :
                              form == "terminal" ? 4U : 0U;
    return static_cast<std::uint8_t>(code);
}

SvgGlyph glyph_of(const Nodes& nodes, const std::uint32_t node, const SvgFont& font) noexcept {
    SvgGlyph glyph{};
    glyph.node = node;
    glyph.unicode = nodes.attribute(node, "unicode");
    glyph.name = trimmed(nodes.attribute(node, "glyph-name"));
    glyph.language = trimmed(nodes.attribute(node, "lang"));
    glyph.horizontal_advance = font_number(nodes, node, "horiz-adv-x", font.horizontal_advance);
    glyph.vertical_advance = font_number(nodes, node, "vert-adv-y", font.vertical_advance);
    glyph.vertical_origin_x = font_number(nodes, node, "vert-origin-x", glyph.horizontal_advance * 0.5F);
    glyph.vertical_origin_y = font_number(nodes, node, "vert-origin-y", font.vertical_origin_y);
    glyph.form = arabic_form(nodes.attribute(node, "arabic-form"));
    const std::string_view orientation = trimmed(nodes.attribute(node, "orientation"));
    glyph.orientation = static_cast<std::uint8_t>(orientation == "h" ? 1U : orientation == "v" ? 2U : 0U);
    return glyph;
}

} // namespace

// The SVG fonts (SVG 1.1 20) into the font tables: each font with its
// font-face (family and metrics), its missing-glyph, its glyphs in
// document order and its hkern and vkern pairs.
// One side of a kern into the index: the comma-separated entries of its
// u list (texts as keys; U+ ranges, with ? as a wildcard digit, as
// ranges) and of its g list (names as keys). A range that does not read
// names nothing; a range holds only a glyph whose text is one character.
void index_kern_side(const std::string_view unicodes, const std::string_view names, const std::uint32_t kern,
                     ReaderTables& tables, std::size_t& keys, std::size_t& ranges) noexcept {
    std::string_view list = unicodes;
    while (!list.empty()) {
        const std::size_t comma = list.find(',');
        const std::string_view entry = trimmed(list.substr(0U, comma));
        list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1U);
        if (entry.size() > 2U && (entry[0] == 'U' || entry[0] == 'u') && entry[1] == '+') {
            const std::string_view range = entry.substr(2U);
            const std::size_t dash = range.find('-');
            const std::string_view low = range.substr(0U, dash);
            const std::string_view high = dash == std::string_view::npos ? low : range.substr(dash + 1U);
            const std::uint32_t from = hex_value(low, '0');
            const std::uint32_t to = hex_value(high, 'f');
            if (from != 0xFFFFFFFFU && to != 0xFFFFFFFFU && ranges < tables.kern_ranges.size()) {
                tables.kern_ranges[ranges] = KernRange{from, to, kern};
                ++ranges;
            }
        } else if (!entry.empty() && keys < tables.kern_keys.size()) {
            tables.kern_keys[keys] = KernKey{entry, kern, 0U};
            ++keys;
        }
    }
    list = names;
    while (!list.empty()) {
        const std::size_t comma = list.find(',');
        const std::string_view entry = trimmed(list.substr(0U, comma));
        list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1U);
        if (!entry.empty() && keys < tables.kern_keys.size()) {
            tables.kern_keys[keys] = KernKey{entry, kern, 1U};
            ++keys;
        }
    }
}

// A font's glyph and kerning indexes (SvgFont, ReaderTables), built once.
void index_font(SvgFont& font, ReaderTables& tables, std::size_t& keys, std::size_t& ranges) noexcept {
    for (std::uint32_t index = 0U; index < font.glyph_count; ++index) {
        tables.glyph_order[font.first_glyph + index] = font.first_glyph + index;
    }
    const std::span<std::uint32_t> order = tables.glyph_order.subspan(font.first_glyph, font.glyph_count);
    std::sort(order.begin(), order.end(), GlyphOrder{tables.glyphs});
    font.first_left_key = static_cast<std::uint32_t>(keys);
    font.first_left_range = static_cast<std::uint32_t>(ranges);
    for (std::uint32_t index = 0U; index < font.kern_count; ++index) {
        const SvgKern& kern = tables.kerns[font.first_kern + index];
        index_kern_side(kern.u1, kern.g1, font.first_kern + index, tables, keys, ranges);
    }
    font.left_key_count = static_cast<std::uint32_t>(keys) - font.first_left_key;
    font.left_range_count = static_cast<std::uint32_t>(ranges) - font.first_left_range;
    font.first_right_key = static_cast<std::uint32_t>(keys);
    font.first_right_range = static_cast<std::uint32_t>(ranges);
    for (std::uint32_t index = 0U; index < font.kern_count; ++index) {
        const SvgKern& kern = tables.kerns[font.first_kern + index];
        index_kern_side(kern.u2, kern.g2, font.first_kern + index, tables, keys, ranges);
    }
    font.right_key_count = static_cast<std::uint32_t>(keys) - font.first_right_key;
    font.right_range_count = static_cast<std::uint32_t>(ranges) - font.first_right_range;
    const std::span<KernKey> left = tables.kern_keys.subspan(font.first_left_key, font.left_key_count);
    std::sort(left.begin(), left.end(), LeftKeyOrder{});
    const std::span<KernKey> right = tables.kern_keys.subspan(font.first_right_key, font.right_key_count);
    std::sort(right.begin(), right.end(), RightKeyOrder{});
    // The first-side ranges stay in kern order (they are added so).
    const std::span<KernRange> right_ranges = tables.kern_ranges.subspan(font.first_right_range, font.right_range_count);
    std::sort(right_ranges.begin(), right_ranges.end(), RangeOrder{});
}

void read_fonts(const Nodes& nodes, ReaderTables& tables) noexcept {
    std::size_t keys = 0U;
    std::size_t ranges = 0U;
    std::size_t fonts = 0U;
    std::size_t glyphs = 0U;
    std::size_t kerns = 0U;
    for (std::uint32_t node = 0U; node < nodes.node_count() && fonts < tables.fonts.size(); ++node) {
        if (!nodes.element(node) || font_part(nodes.name(node)) != FontPart::font) continue;
        SvgFont font{};
        font.node = node;
        for (std::uint32_t child = nodes.first_child(node); child != 0U; child = nodes.next_sibling(child)) {
            if (!nodes.element(child)) continue;
            std::string_view name = nodes.name(child);
            if (name.substr(0U, 4U) == "svg:") name = name.substr(4U);
            if (name != "font-face") continue;
            font.family = trimmed(nodes.attribute(child, "font-family"));
            if (font.family.size() >= 2U && (font.family.front() == '\'' || font.family.front() == '"') &&
                font.family.back() == font.family.front()) {
                font.family = font.family.substr(1U, font.family.size() - 2U);
            }
            const float units = font_number(nodes, child, "units-per-em", 1000.0F);
            font.units = units > 0.0F ? units : 1000.0F;
            font.ascent = font_number(nodes, child, "ascent", font.units * 0.8F);
            font.descent = std::abs(font_number(nodes, child, "descent", font.units * 0.2F));
            font.underline_position = font_number(nodes, child, "underline-position", -font.units * 0.1F);
            font.underline_thickness = font_number(nodes, child, "underline-thickness", font.units * 0.05F);
            font.strike_position = font_number(nodes, child, "strikethrough-position", font.units * 0.3F);
            font.strike_thickness = font_number(nodes, child, "strikethrough-thickness", font.units * 0.05F);
            font.overline_position = font_number(nodes, child, "overline-position", font.ascent);
            font.overline_thickness = font_number(nodes, child, "overline-thickness", font.units * 0.05F);
            break;
        }
        font.horizontal_advance = font_number(nodes, node, "horiz-adv-x", 0.0F);
        font.vertical_advance = font_number(nodes, node, "vert-adv-y", font.units);
        font.vertical_origin_x = font_number(nodes, node, "vert-origin-x", font.horizontal_advance * 0.5F);
        font.vertical_origin_y = font_number(nodes, node, "vert-origin-y", font.ascent);
        // The missing-glyph first, then the glyphs as one range.
        for (std::uint32_t child = nodes.first_child(node); child != 0U; child = nodes.next_sibling(child)) {
            if (!nodes.element(child) || glyphs >= tables.glyphs.size()) continue;
            std::string_view name = nodes.name(child);
            if (name.substr(0U, 4U) == "svg:") name = name.substr(4U);
            if (name != "missing-glyph" || font.missing != no_index) continue;
            tables.glyphs[glyphs] = glyph_of(nodes, child, font);
            font.missing = static_cast<std::uint32_t>(glyphs);
            ++glyphs;
        }
        font.first_glyph = static_cast<std::uint32_t>(glyphs);
        font.first_kern = static_cast<std::uint32_t>(kerns);
        for (std::uint32_t child = nodes.first_child(node); child != 0U; child = nodes.next_sibling(child)) {
            if (!nodes.element(child)) continue;
            std::string_view name = nodes.name(child);
            if (name.substr(0U, 4U) == "svg:") name = name.substr(4U);
            if (name == "glyph" && glyphs < tables.glyphs.size()) {
                tables.glyphs[glyphs] = glyph_of(nodes, child, font);
                ++glyphs;
            } else if ((name == "hkern" || name == "vkern") && kerns < tables.kerns.size()) {
                SvgKern& kern = tables.kerns[kerns];
                kern.u1 = nodes.attribute(child, "u1");
                kern.u2 = nodes.attribute(child, "u2");
                kern.g1 = nodes.attribute(child, "g1");
                kern.g2 = nodes.attribute(child, "g2");
                kern.k = font_number(nodes, child, "k", 0.0F);
                kern.vertical = name == "vkern";
                ++kerns;
            }
        }
        font.glyph_count = static_cast<std::uint32_t>(glyphs) - font.first_glyph;
        font.kern_count = static_cast<std::uint32_t>(kerns) - font.first_kern;
        if (!font.family.empty()) {
            index_font(font, tables, keys, ranges);
            tables.fonts[fonts] = font;
            ++fonts;
        }
    }
    tables.fonts = tables.fonts.first(fonts);
}

ReadError Walker::run() noexcept {
    if (!options_.element.empty()) {
        selected_ = options_.element.front() == '/' ? find_path(options_.element) : find_id(options_.element);
        if (selected_ == no_index) { return ReadError::missing_element; }
    }
    for (PathEntry& entry : tables_.paths) {
        entry.done = false;
        entry.path = no_index;
        entry.box = Box{};
    }
    for (GradientEntry& entry : tables_.gradients) {
        const std::uint32_t node = entry.node;
        entry = GradientEntry{};
        entry.node = node;
    }
    if (!read_root()) return error_ == ReadError::none ? ReadError::internal : error_;
    while (top_ > 0U && error_ == ReadError::none) {
        WalkFrame& frame = tables_.frames[top_ - 1U];
        if (frame.next == 0U || (frame.switch_group && frame.switch_taken)) {
            if (frame.text_content) close_text(frame);
            if (frame.group_open) close_group();
            if (frame.kind == FrameKind::mask_content) end_mask_content(frame);
            // A container's mask: its content after the container closes,
            // as a frame of its own above the container's parent.
            const PendingMask mask = frame.kind == FrameKind::mask_content ? PendingMask{} : frame.mask;
            const WalkFrame closed = frame;
            --top_;
            if (mask.record != no_index) static_cast<void>(begin_mask_content(mask, closed));
            continue;
        }
        const std::uint32_t child = frame.next;
        frame.next = frame.single ? 0U : nodes_.next_sibling(child);
        visit(child);
    }
    return error_;
}

} // namespace detail

namespace {

using detail::Census;
using detail::GradientEntry;
using detail::IdEntry;
using detail::PathEntry;
using detail::ReaderTables;
using detail::Rule;
using detail::Tag;

ReadFailure failure_of(const ReadError error) noexcept {
    ReadFailure failure{};
    failure.error = error;
    return failure;
}

bool aligned(const std::span<std::byte> block) noexcept {
    const bool result = (reinterpret_cast<std::uintptr_t>(block.data()) % reader_block_alignment) == 0U;
    return result;
}

// Whether `element` holds text content as the walk reads it (Walker::visit:
// a text element, or an anchor inside text content). `root` receives the
// outermost text element of that content (the paragraphs' holder) and
// `area` whether a textArea is among them. The census counts by this rule,
// so every run the walk lays out was counted.
bool holds_text(const detail::Nodes& nodes, const std::uint32_t element, const std::uint32_t depth, std::uint32_t& root,
                bool& area) noexcept {
    root = no_index;
    area = false;
    std::uint32_t up = element;
    std::uint32_t steps = 0U;
    while (up != no_index && steps <= depth) {
        const Tag tag = detail::classify(nodes.name(up));
        if (tag == Tag::text) {
            root = up;
            if (detail::text_kind(nodes.name(up)) == detail::TextKind::text_area) area = true;
        } else if (tag != Tag::anchor) {
            break;
        }
        up = nodes.parent(up);
        ++steps;
    }
    return root != no_index;
}

// The first node past `element`'s content (nodes are in document order, an
// element before its content), or `count` when nothing follows it.
std::uint32_t content_end(const detail::Nodes& nodes, const std::uint32_t element, const std::size_t count) noexcept {
    for (std::uint32_t at = element; at != no_index; at = nodes.parent(at)) {
        const std::uint32_t sibling = nodes.next_sibling(at);
        if (sibling != 0U) return sibling;
    }
    return static_cast<std::uint32_t>(count);
}

// The nodes a walk can visit more than once, which alone need a style memo:
// those inside an element a use can name (one with an id, the root apart,
// which holds every use and so cannot be one's target) or inside a mask.
// Every other node is visited once and computes its style once. Answers how
// many there are; with `slots` one a node, gives each of them its memo
// index in document order and every other node no_index. The census counts
// with no slots and inspect() assigns with them, so the two agree by
// construction.
std::size_t memo_revisited(const detail::Nodes& nodes, const std::size_t count,
                           const std::span<std::uint32_t> slots) noexcept {
    std::size_t memos = 0U;
    bool open = false;
    std::uint32_t open_end = 0U;
    for (std::uint32_t node = 0U; node < count; ++node) {
        if (open && node >= open_end) open = false;
        if (!open && node != 0U && nodes.element(node)) {
            bool has_id = false;
            (void)nodes.attribute(node, "id", has_id);
            if (has_id || detail::classify(nodes.name(node)) == Tag::mask) {
                open = true;
                open_end = content_end(nodes, node, count);
            }
        }
        if (!slots.empty()) slots[node] = open ? static_cast<std::uint32_t>(memos) : no_index;
        if (open) ++memos;
    }
    return memos;
}

// What the work block holds for this document. With no text provider
// (`text` false) the walk skips all text, so nothing is held for it.
Census census_of(const stxlib::xml::Document& document, const Limits& limits, const bool text,
                 Diagnostics& diagnostics) noexcept {
    const detail::Nodes nodes(document);
    Census census{};
    census.nodes = nodes.node_count();
    bool expands = false;
    bool rotates = false;
    std::size_t list_bound = 0U;
    std::size_t longest = 0U;
    std::size_t text_total = 0U;
    std::size_t text_nodes = 0U;
    // The bidi tables restart with each paragraph (Walker::open_paragraph),
    // and a paragraph lies inside one outermost text element: they are
    // sized by the largest such element. Its nodes are consecutive in
    // document order, so one running total is folded at each change.
    std::uint32_t paragraph_root = no_index;
    std::size_t paragraph_bytes = 0U;
    std::size_t largest_paragraph = 0U;
    for (std::uint32_t node = 0U; node < census.nodes; ++node) {
        if (!nodes.element(node)) {
            // A <style> sheet that sets a bidi property.
            const std::uint32_t sheet = nodes.parent(node);
            if (sheet != no_index && detail::classify(nodes.name(sheet)) == Tag::style &&
                detail::mentions_bidi(nodes.text(node))) {
                census.bidi = true;
            }
            // A run's text: the longest sizes the scratch; a textArea's
            // runs bound its segments (one a byte at most, and a carried
            // space).
            const std::uint32_t holder = nodes.parent(node);
            std::uint32_t root = no_index;
            bool area = false;
            if (!text || holder == no_index || !holds_text(nodes, holder, limits.depth, root, area)) continue;
            const std::string_view run = nodes.text(node);
            const std::size_t bytes = run.size();
            longest = std::max(longest, bytes);
            text_total += bytes;
            ++text_nodes;
            if (root != paragraph_root) {
                largest_paragraph = std::max(largest_paragraph, paragraph_bytes);
                paragraph_root = root;
                paragraph_bytes = 0U;
            }
            paragraph_bytes += bytes + 1U;
            for (const char byte : run) {
                if (static_cast<unsigned char>(byte) >= 0x80U) {
                    census.bidi = true;
                    break;
                }
            }
            if (area) census.segments += bytes + 1U;
            continue;
        }
        bool has_id = false;
        (void)nodes.attribute(node, "id", has_id);
        if (has_id) ++census.ids;
        const Tag tag = detail::classify(nodes.name(node));
        for (std::size_t index = 0U; index < nodes.attribute_count(node) && !census.bidi; ++index) {
            const std::string_view name = nodes.attribute_name(node, index);
            if (detail::mentions_bidi(name) || (name == "style" && detail::mentions_bidi(nodes.attribute_value(node, index)))) {
                census.bidi = true;
            }
        }
        // SVG fonts: their glyphs' paths are read into the path scratch.
        const detail::FontPart font_part = detail::font_part(nodes.name(node));
        if (font_part == detail::FontPart::font) {
            ++census.fonts;
            ++census.glyphs;
        } else if (font_part == detail::FontPart::glyph) {
            ++census.glyphs;
            const std::string_view text = nodes.attribute(node, "d");
            const stxlib::path_data::Result measured =
                stxlib::path_data::measure(stxlib::View<char>(text.data(), text.size()));
            if (measured.verb_count > census.path_verbs) census.path_verbs = measured.verb_count;
            if (measured.point_count > census.path_points) census.path_points = measured.point_count;
        } else if (font_part == detail::FontPart::kern) {
            ++census.kerns;
            // Its list entries for the kerning index: at most one more
            // than the commas of each list.
            constexpr std::array<std::string_view, 4> lists{"u1", "u2", "g1", "g2"};
            for (const std::string_view list_name : lists) {
                const std::string_view list = nodes.attribute(node, list_name);
                if (list.empty()) continue;
                census.kern_entries += static_cast<std::size_t>(std::count(list.begin(), list.end(), ',')) + 1U;
            }
        }
        if (tag == Tag::use || tag == Tag::mask) { expands = true; }
        if ((tag == Tag::text || tag == Tag::anchor) && text) {
            // An element of text content: its formatting characters count
            // to its paragraph.
            std::uint32_t root = no_index;
            bool area = false;
            if (holds_text(nodes, node, limits.depth, root, area)) {
                if (root != paragraph_root) {
                    largest_paragraph = std::max(largest_paragraph, paragraph_bytes);
                    paragraph_root = root;
                    paragraph_bytes = 0U;
                }
                paragraph_bytes += 16U;
            }
        }
        if (tag == Tag::text && text) {
            // Each element may begin a chunk, and so may each value of its
            // x and y lists (at least one byte a value and a separator
            // between: no more than half the bytes and one).
            ++census.chunks;
            const detail::TextKind kind = detail::text_kind(nodes.name(node));
            if (kind == detail::TextKind::text_area) census.areas = true;
            if (kind == detail::TextKind::text_path) {
                // An SVG font run samples its path in the path scratch.
                const std::string_view own = nodes.attribute(node, "path");
                const stxlib::path_data::Result measured =
                    stxlib::path_data::measure(stxlib::View<char>(own.data(), own.size()));
                if (measured.verb_count > census.path_verbs) census.path_verbs = measured.verb_count;
                if (measured.point_count > census.path_points) census.path_points = measured.point_count;
            }
            if (kind == detail::TextKind::tbreak) ++census.segments;
            bool sized = false;
            (void)nodes.attribute(node, "textLength", sized);
            if (sized) ++census.lengths;
            constexpr std::array<std::string_view, 5> keys{"x", "y", "dx", "dy", "rotate"};
            for (std::size_t key = 0U; key < keys.size(); ++key) {
                const std::string_view list = detail::trimmed(nodes.attribute(node, keys[key]));
                if (list.empty()) continue;
                if (key == 4U) rotates = true;
                // Its values, and one for a space carried before the element.
                const std::size_t bound = std::min<std::size_t>(65536, list.size() / 2 + 2);
                list_bound = std::max(list_bound, bound);
                if (key < 2U) census.chunks += bound;
            }
        }
        if (detail::is_shape(tag)) { ++census.shapes; }
        if (detail::is_gradient(tag)) ++census.gradients;
        if (tag == Tag::path) {
            const std::string_view text = nodes.attribute(node, "d");
            const stxlib::path_data::Result measured =
                stxlib::path_data::measure(stxlib::View<char>(text.data(), text.size()));
            if (measured.verb_count > census.path_verbs) census.path_verbs = measured.verb_count;
            if (measured.point_count > census.path_points) census.path_points = measured.point_count;
        }
        if (tag == Tag::style) {
            for (std::uint32_t child = nodes.first_child(node); child != 0U; child = nodes.next_sibling(child)) {
                if (!nodes.element(child)) detail::read_rules(nodes.text(child), std::span<Rule>(), census.rules,
                                                              diagnostics);
            }
        }
    }
    const std::size_t frames = static_cast<std::size_t>(limits.depth) * (static_cast<std::size_t>(limits.use_depth) + 1U);
    // Twice the walk's own depth: room for masks' content frames.
    census.frames = (frames < 2048U ? frames * 2U : 4096U) + 2U;
    // The scratch holds a run and a carried space; the places, what the
    // longest list reaches, or every character of the longest run when a
    // rotate list may reach it, up to 65,536.
    if (census.chunks != 0U) census.text_bytes = longest + 1U;
    census.positions = std::min<std::size_t>(65536, std::max(list_bound, rotates ? longest + 1U : 0U));
    // Without a use or mask the live frames are a single XML ancestor
    // chain. Even a tiny icon used to initialize thousands of frames.
    // Through a use, an element's chunks, textLength records and segments
    // recur for each instance.
    if (expands && census.chunks) {
        const std::size_t instances = std::min(limits.visits, limits.draws);
        census.chunks = std::max<std::size_t>(census.chunks, instances);
        if (census.lengths != 0U) census.lengths = std::max<std::size_t>(census.lengths, instances);
        if (census.segments != 0U) census.segments += instances;
    }
    // Bidi: a run or segment a character at most (and one a text node);
    // the paragraph, every run's text with each element's formatting
    // characters. Past these through a use, a run is laid out whole.
    if (census.bidi && census.chunks != 0U) {
        census.pieces = text_total + text_nodes + 1U;
        census.parts = census.pieces + census.segments;
        largest_paragraph = std::max(largest_paragraph, paragraph_bytes);
        census.bidi_bytes = largest_paragraph + 64U;
        if (expands) {
            const std::size_t instances = std::min<std::size_t>(std::min(limits.visits, limits.draws), 65536U);
            census.pieces += instances;
            census.parts += instances;
        }
    } else {
        census.bidi = false;
    }
    if (!expands) {
        census.frames = std::min(census.frames, std::min<std::size_t>(census.nodes, limits.depth) + 2U);
    } else {
        census.styles = memo_revisited(nodes, census.nodes, std::span<std::uint32_t>());
    }
    return census;
}

struct WorkLayout final {
    std::size_t tables{0U};
    std::size_t tags{0U};
    std::size_t styles{0U};
    std::size_t style_slots{0U};
    std::size_t text_lists{0U};
    std::size_t glyph_order{0U};
    std::size_t kern_keys{0U};
    std::size_t kern_ranges{0U};
    std::size_t advances{};
    std::size_t positions{};
    std::size_t places{};
    std::size_t lengths{};
    std::size_t segments{};
    std::size_t scratch{};
    std::size_t breaks{};
    std::size_t parts{};
    std::size_t pieces{};
    std::size_t bidi_text{};
    std::size_t bidi_levels{};
    std::size_t order{};
    std::size_t fonts{};
    std::size_t glyphs{};
    std::size_t kerns{};
    std::size_t ids{0U};
    std::size_t rules{0U};
    std::size_t paths{0U};
    std::size_t gradients{0U};
    std::size_t frames{0U};
    std::size_t verbs{0U};
    std::size_t points{0U};
    std::size_t total{0U};
};

WorkLayout layout_of(const Census& census) noexcept {
    WorkLayout layout{};
    std::size_t at = 0U;
    layout.tables = at;
    at += detail::rounded16(sizeof(ReaderTables));
    layout.positions = at;
    at += detail::rounded16(census.positions * sizeof(TextPosition));
    layout.places = at;
    at += detail::rounded16(census.positions * sizeof(detail::CharacterPlace));
    layout.advances = at;
    at += detail::rounded16(census.chunks * sizeof(float));
    layout.lengths = at;
    at += detail::rounded16(census.lengths * sizeof(detail::LengthEntry));
    layout.segments = at;
    at += detail::rounded16(census.segments * sizeof(detail::Segment));
    layout.scratch = at;
    at += detail::rounded16(census.text_bytes);
    layout.breaks = at;
    at += detail::rounded16(census.areas ? census.text_bytes * sizeof(stxlib::textlayout::LineBreak) : 0U);
    layout.parts = at;
    at += detail::rounded16(census.parts * sizeof(detail::Part));
    layout.pieces = at;
    at += detail::rounded16(census.pieces * sizeof(detail::Piece));
    layout.bidi_text = at;
    at += detail::rounded16(census.bidi_bytes);
    layout.bidi_levels = at;
    at += detail::rounded16(census.bidi_bytes);
    layout.order = at;
    at += detail::rounded16(census.pieces * sizeof(std::uint32_t));
    layout.fonts = at;
    at += detail::rounded16(census.fonts * sizeof(detail::SvgFont));
    layout.glyphs = at;
    at += detail::rounded16(census.glyphs * sizeof(detail::SvgGlyph));
    layout.kerns = at;
    at += detail::rounded16(census.kerns * sizeof(detail::SvgKern));
    layout.glyph_order = at;
    at += detail::rounded16(census.glyphs * sizeof(std::uint32_t));
    layout.kern_keys = at;
    at += detail::rounded16(census.kern_entries * sizeof(detail::KernKey));
    layout.kern_ranges = at;
    at += detail::rounded16(census.kern_entries * sizeof(detail::KernRange));
    layout.tags = at;
    at += detail::rounded16(census.nodes * sizeof(Tag));
    layout.styles = at;
    at += detail::rounded16(census.styles * sizeof(detail::StyleMemo));
    layout.style_slots = at;
    at += detail::rounded16((census.styles != 0U ? census.nodes : 0U) * sizeof(std::uint32_t));
    layout.text_lists = at;
    at += detail::rounded16((census.chunks != 0U ? census.nodes : 0U) * sizeof(detail::TextLists));
    layout.ids = at;
    at += detail::rounded16(census.ids * sizeof(IdEntry));
    layout.rules = at;
    at += detail::rounded16(census.rules * sizeof(Rule));
    layout.paths = at;
    at += detail::rounded16(census.shapes * sizeof(PathEntry));
    layout.gradients = at;
    at += detail::rounded16(census.gradients * sizeof(GradientEntry));
    layout.frames = at;
    at += detail::rounded16(census.frames * sizeof(detail::FrameSlot));
    layout.verbs = at;
    at += detail::rounded16(census.path_verbs * sizeof(stxlib::path_data::Verb));
    layout.points = at;
    at += detail::rounded16(census.path_points * sizeof(stxlib::path_data::Point));
    layout.total = at;
    return layout;
}

template <typename Record>
std::span<Record> carve(const std::span<std::byte> block, const std::size_t offset, const std::size_t count) noexcept {
    Record* const first = reinterpret_cast<Record*>(block.data() + offset);
    for (std::size_t index = 0U; index < count; ++index) new (first + index) Record{};
    const std::span<Record> records(first, count);
    return records;
}

} // namespace

std::string_view read_error_name(const ReadError error) noexcept {
    constexpr std::array<std::string_view, 21> names{
        "none",          "invalid_limits",     "input_too_large",   "xml",           "not_svg",
        "depth_exceeded", "draws_exceeded",    "verbs_exceeded",    "points_exceeded", "gradients_exceeded",
        "slots_exceeded", "use_depth_exceeded", "reference_cycle",  "css_rules_exceeded", "names_exceeded",
        "visits_exceeded", "block_too_small",  "misuse",            "out_of_memory", "internal", "missing_element"};
    const std::size_t index = static_cast<std::size_t>(error);
    const std::string_view name = index < names.size() ? names[index] : std::string_view("unknown");
    return name;
}

Reader::~Reader() {
    if (document_ != nullptr) (*document_).~Document();
    if (storage_ != nullptr) (*storage_).~Storage();
}

std::size_t Reader::xml_block_bytes(const std::span<const char> svg, const Limits& limits) noexcept {
    if (!detail::valid_limits(limits) || svg.size() > limits.input_bytes) return 0U;
    const stxlib::xml::Limits xml_limits = detail::xml_limits(svg.size(), limits);
    const stxlib::xml::StorageLimits storage_limits = detail::drawing_storage(xml_limits);
    const std::size_t storage = stxlib::xml::storage_bytes(storage_limits);
    if (storage == 0U) return 0U;
    const std::size_t total = detail::rounded16(sizeof(stxlib::xml::Storage)) +
                              detail::rounded16(sizeof(stxlib::xml::Document)) + storage;
    return total;
}

ReadFailure Reader::parse(const std::span<const char> svg, const Limits& limits,
                          const std::span<std::byte> xml_block) noexcept {
    if (stage_ != Stage::fresh) return failure_of(ReadError::misuse);
    stage_ = Stage::failed;
    if (!detail::valid_limits(limits)) return failure_of(ReadError::invalid_limits);
    if (svg.size() > limits.input_bytes) return failure_of(ReadError::input_too_large);
    const std::size_t needed = xml_block_bytes(svg, limits);
    if (needed == 0U || xml_block.size() < needed || !aligned(xml_block)) return failure_of(ReadError::block_too_small);
    limits_ = limits;
    const std::size_t storage_at = 0U;
    const std::size_t document_at = detail::rounded16(sizeof(stxlib::xml::Storage));
    const std::size_t tables_at = document_at + detail::rounded16(sizeof(stxlib::xml::Document));
    storage_ = new (xml_block.data() + storage_at) stxlib::xml::Storage();
    const stxlib::xml::Limits xml_limits = detail::xml_limits(svg.size(), limits);
    const stxlib::xml::StorageLimits storage_limits = detail::drawing_storage(xml_limits);
    const stxlib::xml::SetUp set_up =
        (*storage_).set_up(xml_block.data() + tables_at, xml_block.size() - tables_at, storage_limits);
    if (set_up != stxlib::xml::SetUp::accepted) return failure_of(ReadError::block_too_small);
    stxlib::xml::ReadResult result =
        (*storage_).read(stxlib::View<char>(svg.data(), svg.size()), xml_limits, stxlib::xml::ReadMode::lenient);
    if (!result.succeeded()) {
        ReadFailure failure = failure_of(ReadError::xml);
        const stxlib::xml::ReadFailure* const error = result.error();
        if (error != nullptr) {
            failure.xml_error = static_cast<std::uint8_t>((*error).error);
            failure.line = (*error).position.line;
            failure.column = (*error).position.column;
        }
        return failure;
    }
    stxlib::xml::Document* const read = result.document();
    document_ = new (xml_block.data() + document_at) stxlib::xml::Document(static_cast<stxlib::xml::Document&&>(*read));
    const detail::Nodes nodes(*document_);
    if (!(*document_).has_root() || detail::classify(nodes.name(0U)) != Tag::svg) return failure_of(ReadError::not_svg);
    Diagnostics ignored{};
    const Census census = census_of(*document_, limits, options_.text != nullptr, ignored);
    if (census.rules > limits.css_rules) return failure_of(ReadError::css_rules_exceeded);
    census_ = census;
    work_bytes_ = layout_of(census).total;
    stage_ = Stage::parsed;
    return failure_of(ReadError::none);
}

std::size_t Reader::work_bytes() const noexcept {
    const std::size_t bytes = stage_ == Stage::parsed ? work_bytes_ : 0U;
    return bytes;
}

ReadFailure Reader::inspect(const std::span<std::byte> work_block) noexcept {
    if (stage_ != Stage::parsed) return failure_of(ReadError::misuse);
    stage_ = Stage::failed;
    if (work_block.size() < work_bytes_ || !aligned(work_block)) return failure_of(ReadError::block_too_small);
    const Census& census = census_;
    const WorkLayout layout = layout_of(census);
    if (layout.total != work_bytes_) return failure_of(ReadError::internal);
    tables_ = new (work_block.data() + layout.tables) ReaderTables();
    ReaderTables& tables = *tables_;
    tables.positions = carve<TextPosition>(work_block, layout.positions, census.positions);
    tables.places = carve<detail::CharacterPlace>(work_block, layout.places, census.positions);
    tables.advances = carve<float>(work_block, layout.advances, census.chunks);
    tables.lengths = carve<detail::LengthEntry>(work_block, layout.lengths, census.lengths);
    tables.segments = carve<detail::Segment>(work_block, layout.segments, census.segments);
    tables.scratch = carve<char>(work_block, layout.scratch, census.text_bytes);
    tables.breaks = carve<stxlib::textlayout::LineBreak>(work_block, layout.breaks,
                                                         census.areas ? census.text_bytes : 0U);
    tables.parts = carve<detail::Part>(work_block, layout.parts, census.parts);
    tables.pieces = carve<detail::Piece>(work_block, layout.pieces, census.pieces);
    tables.bidi_text = carve<char>(work_block, layout.bidi_text, census.bidi_bytes);
    tables.bidi_levels = carve<std::uint8_t>(work_block, layout.bidi_levels, census.bidi_bytes);
    tables.order = carve<std::uint32_t>(work_block, layout.order, census.pieces);
    tables.fonts = carve<detail::SvgFont>(work_block, layout.fonts, census.fonts);
    tables.glyphs = carve<detail::SvgGlyph>(work_block, layout.glyphs, census.glyphs);
    tables.kerns = carve<detail::SvgKern>(work_block, layout.kerns, census.kerns);
    tables.glyph_order = carve<std::uint32_t>(work_block, layout.glyph_order, census.glyphs);
    tables.kern_keys = carve<detail::KernKey>(work_block, layout.kern_keys, census.kern_entries);
    tables.kern_ranges = carve<detail::KernRange>(work_block, layout.kern_ranges, census.kern_entries);
    tables.tags = carve<Tag>(work_block, layout.tags, census.nodes);
    tables.styles = carve<detail::StyleMemo>(work_block, layout.styles, census.styles);
    tables.style_slots =
        carve<std::uint32_t>(work_block, layout.style_slots, census.styles != 0U ? census.nodes : 0U);
    tables.text_lists =
        carve<detail::TextLists>(work_block, layout.text_lists, census.chunks != 0U ? census.nodes : 0U);
    tables.ids = carve<IdEntry>(work_block, layout.ids, census.ids);
    tables.rules = carve<Rule>(work_block, layout.rules, census.rules);
    tables.paths = carve<PathEntry>(work_block, layout.paths, census.shapes);
    tables.gradients = carve<GradientEntry>(work_block, layout.gradients, census.gradients);
    tables.frames.slots = carve<detail::FrameSlot>(work_block, layout.frames, census.frames);
    tables.scratch_verbs = carve<stxlib::path_data::Verb>(work_block, layout.verbs, census.path_verbs);
    tables.scratch_points = carve<stxlib::path_data::Point>(work_block, layout.points, census.path_points);
    const detail::Nodes nodes(*document_);
    if (!tables.style_slots.empty()) {
        const std::size_t memos = memo_revisited(nodes, census.nodes, tables.style_slots);
        if (memos != tables.styles.size()) return failure_of(ReadError::internal);
    }
    std::size_t ids = 0U;
    std::size_t shapes = 0U;
    std::size_t gradients = 0U;
    std::size_t rules = 0U;
    for (std::uint32_t node = 0U; node < census.nodes; ++node) {
        if (!nodes.element(node)) {
            tables.tags[node] = Tag::text_node;
            continue;
        }
        const Tag tag = detail::classify(nodes.name(node));
        tables.tags[node] = tag;
        // Text content's position lists, counted once for every visit.
        if ((tag == Tag::text || tag == Tag::anchor) && node < tables.text_lists.size()) {
            for (std::size_t key = 0U; key < detail::place_keys.size(); ++key) {
                const std::string_view list = detail::trimmed(nodes.attribute(node, detail::place_keys[key]));
                tables.text_lists[node].tokens[key] = static_cast<std::uint32_t>(detail::list_count(list));
            }
        }
        bool has_id = false;
        const std::string_view id = nodes.attribute(node, "id", has_id);
        if (has_id && ids < tables.ids.size()) {
            tables.ids[ids] = IdEntry{id, node};
            ++ids;
        }
        if (detail::is_shape(tag) && shapes < tables.paths.size()) {
            tables.paths[shapes].node = node;
            ++shapes;
        }
        if (detail::is_gradient(tag) && gradients < tables.gradients.size()) {
            tables.gradients[gradients].node = node;
            ++gradients;
        }
        if (tag == Tag::style) {
            for (std::uint32_t child = nodes.first_child(node); child != 0U; child = nodes.next_sibling(child)) {
                if (!nodes.element(child)) detail::read_rules(nodes.text(child), tables.rules, rules,
                                                              tables.rule_diagnostics);
            }
        }
    }
    std::sort(tables.ids.begin(), tables.ids.end(), detail::IdOrder{});
    detail::sort_rules(tables.rules);
    if (census.fonts != 0U) detail::read_fonts(nodes, tables);
    // Text first takes its measuring walks (detail::Pass).
    if (options_.text != nullptr && census.chunks != 0U) {
        if (census.bidi) {
            detail::Walker levels(*document_, tables, limits_, detail::Pass::levels, std::span<std::byte>(),
                                  Counts{}, options_);
            const ReadError split = levels.run();
            if (split != ReadError::none) return failure_of(split);
        }
        if (census.lengths != 0U) {
            detail::Walker lengths(*document_, tables, limits_, detail::Pass::lengths, std::span<std::byte>(),
                                   Counts{}, options_);
            const ReadError measured = lengths.run();
            if (measured != ReadError::none) return failure_of(measured);
        }
        detail::Walker widths(*document_, tables, limits_, detail::Pass::widths, std::span<std::byte>(), Counts{},
                              options_);
        const ReadError measured = widths.run();
        if (measured != ReadError::none) return failure_of(measured);
    }
    detail::Walker walker(*document_, tables, limits_, detail::Pass::count, std::span<std::byte>(), Counts{},
                          options_);
    const ReadError error = walker.run();
    if (error != ReadError::none) return failure_of(error);
    counts_ = walker.counts();
    if (stx_svg::drawing_bytes(counts_) == 0U) return failure_of(ReadError::draws_exceeded);
    stage_ = Stage::inspected;
    return failure_of(ReadError::none);
}

std::size_t Reader::drawing_bytes() const noexcept {
    const std::size_t bytes = stage_ == Stage::inspected ? stx_svg::drawing_bytes(counts_) : 0U;
    return bytes;
}

ReadFailure Reader::write(const std::span<std::byte> drawing_block) noexcept {
    if (stage_ != Stage::inspected) return failure_of(ReadError::misuse);
    stage_ = Stage::failed;
    const std::size_t bytes = stx_svg::drawing_bytes(counts_);
    if (drawing_block.size() < bytes || (reinterpret_cast<std::uintptr_t>(drawing_block.data()) % block_alignment) != 0U) {
        return failure_of(ReadError::block_too_small);
    }
    std::memset(drawing_block.data(), 0, bytes);
    detail::Walker walker(*document_, *tables_, limits_, detail::Pass::write, drawing_block.first(bytes), counts_,
                          options_);
    const ReadError error = walker.run();
    if (error != ReadError::none) return failure_of(error);
    for (std::size_t index = 0U; index < table_count; ++index) {
        if (walker.counts().entries[index] != counts_.entries[index]) return failure_of(ReadError::internal);
    }
    DrawingHeader header{};
    header.bytes = static_cast<std::uint32_t>(bytes);
    for (std::size_t index = 0U; index < table_count; ++index) {
        header.tables[index].offset = static_cast<std::uint32_t>(walker.offset(index));
        header.tables[index].count = counts_.entries[index];
    }
    header.frame = walker.frame();
    header.diagnostics = walker.diagnostics();
    // The style sheets' skips, read once by inspect (saturating, as count_skipped).
    for (std::size_t index = 0U; index < header.diagnostics.counts.size(); ++index) {
        const std::uint64_t sum = static_cast<std::uint64_t>(header.diagnostics.counts[index]) +
                                  (*tables_).rule_diagnostics.counts[index];
        header.diagnostics.counts[index] = sum > 0xFFFFFFFFU ? 0xFFFFFFFFU : static_cast<std::uint32_t>(sum);
    }
    std::memcpy(drawing_block.data(), &header, sizeof(header));
    stage_ = Stage::written;
    return failure_of(ReadError::none);
}

OwnedDrawing OwnedDrawing::adopt(const std::span<const std::byte> bytes, OpenError& error) {
    OwnedDrawing owned{};
    const std::size_t chunks = (bytes.size() + reader_block_alignment - 1U) / reader_block_alignment;
    owned.block_.reset(new (std::nothrow) Chunk[chunks == 0U ? 1U : chunks]);
    if (owned.block_ == nullptr) {
        error = OpenError::truncated;
        owned.failure_.error = ReadError::out_of_memory;
        return owned;
    }
    std::byte* const target = reinterpret_cast<std::byte*>(owned.block_.get());
    if (!bytes.empty()) std::memcpy(target, bytes.data(), bytes.size());
    owned.drawing_ = Drawing::open(std::span<const std::byte>(target, bytes.size()), error);
    if (error != OpenError::none) owned.failure_.error = ReadError::internal;
    return owned;
}

namespace {

struct Chunk16 final {
    alignas(reader_block_alignment) std::byte bytes[reader_block_alignment];
};

std::unique_ptr<Chunk16[]> allocate_block(const std::size_t bytes) noexcept {
    const std::size_t chunks = (bytes + reader_block_alignment - 1U) / reader_block_alignment;
    std::unique_ptr<Chunk16[]> block(new (std::nothrow) Chunk16[chunks == 0U ? 1U : chunks]);
    return block;
}

std::span<std::byte> bytes_of(const std::unique_ptr<Chunk16[]>& block, const std::size_t bytes) noexcept {
    const std::span<std::byte> span(reinterpret_cast<std::byte*>(block.get()), bytes);
    return span;
}

} // namespace

OwnedDrawing read_drawing(const std::span<const char> svg, const Limits& limits) {
    return read_drawing(svg, limits, ReadOptions{});
}

OwnedDrawing read_drawing(const std::span<const char> svg, const Limits& limits, const ReadOptions options) {
    OwnedDrawing owned{};
    // The blocks are declared before the reader that builds into them, so
    // they outlive it: ~Reader ends the document and storage it placed in
    // the XML block (locals end in reverse order of declaration).
    std::unique_ptr<Chunk16[]> xml_block{};
    std::unique_ptr<Chunk16[]> work_block{};
    Reader reader(options);
    const std::size_t xml_bytes = Reader::xml_block_bytes(svg, limits);
    if (xml_bytes == 0U) {
        owned.failure_.error = detail::valid_limits(limits) ? ReadError::input_too_large : ReadError::invalid_limits;
        return owned;
    }
    xml_block = allocate_block(xml_bytes);
    if (xml_block == nullptr) {
        owned.failure_.error = ReadError::out_of_memory;
        return owned;
    }
    owned.failure_ = reader.parse(svg, limits, bytes_of(xml_block, xml_bytes));
    if (!owned.succeeded()) return owned;
    const std::size_t work_bytes = reader.work_bytes();
    work_block = allocate_block(work_bytes);
    if (work_block == nullptr) {
        owned.failure_.error = ReadError::out_of_memory;
        return owned;
    }
    owned.failure_ = reader.inspect(bytes_of(work_block, work_bytes));
    if (!owned.succeeded()) return owned;
    const std::size_t drawing_bytes = reader.drawing_bytes();
    const std::size_t chunks = (drawing_bytes + reader_block_alignment - 1U) / reader_block_alignment;
    owned.block_.reset(new (std::nothrow) OwnedDrawing::Chunk[chunks]);
    if (owned.block_ == nullptr) {
        owned.failure_.error = ReadError::out_of_memory;
        return owned;
    }
    const std::span<std::byte> drawing_block(reinterpret_cast<std::byte*>(owned.block_.get()), drawing_bytes);
    owned.failure_ = reader.write(drawing_block);
    if (!owned.succeeded()) return owned;
    OpenError error = OpenError::none;
    owned.drawing_ = Drawing::open(drawing_block, error);
    if (error != OpenError::none) owned.failure_.error = ReadError::internal;
    return owned;
}

} // namespace stx_svg
