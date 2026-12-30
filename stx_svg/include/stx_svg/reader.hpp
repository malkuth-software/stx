#pragma once

// stx_svg::Reader: SVG text to a Drawing (drawing.hpp), in bounded memory.
//
// The subset is SVG Tiny 1.2 plus what real icon and illustration files
// use (DESIGN.md, "SVG Tiny 1.2, sorted"): svg, g, defs, use, symbol,
// switch, a; path, rect, circle, ellipse, line, polyline, polygon; fill,
// stroke and their properties, opacity, display, visibility, vector-effect;
// linear and radial gradients with href inheritance; solidColor; clipPath;
// presentation attributes, the style attribute and <style> rules with
// simple selectors (type, .class, #id, *, and compounds of them);
// currentColor and var() paints, which become slots; text, tspan,
// textPath, textArea and tbreak, outlined through a TextSource (below) or,
// without one, skipped and counted. Images, patterns, markers and filters
// are skipped and counted (Q5 of DESIGN_OUTPUT_FIRST.md); animation and
// script are ignored by decision.
//
// The XML underneath is stxlib::xml's flat document (lenient mode), read
// into a caller block: the reader walks its node array without recursion.
//
// Bounded memory, in four steps with three caller blocks, each sized before
// the work it hosts (the PNG decoder's inspect, measure, read):
//   1. xml_block_bytes(svg, limits) -> parse(svg, limits, xml_block)
//   2. work_bytes() -> inspect(work_block): the id index, the style rules,
//      the frame stack; then a counting walk that checks every limit and
//      counts every table, writing nothing;
//   3. drawing_bytes() -> write(drawing_block): the same walk, writing.
// The counting walk and the writing walk are one function in two modes, so
// their counts agree; a disagreement is an internal refusal, never a write
// outside the block. Nothing recurses; every table is a named refusal when
// full. A `use` chain is bounded by the visit limit, a cycle is refused.
//
// A Reader reads one document; the blocks must outlive it (the drawing
// block outlives it as the drawing). read_drawing() does all of it with
// allocated blocks.

#include "stx_svg/drawing.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

namespace stxlib::xml {
class Storage;
class Document;
} // namespace stxlib::xml

namespace stx_svg {

// Text. The reader owns the SVG side of text: the cascade of its
// properties, white space (xml:space), the character positions of the x, y,
// dx, dy and rotate lists across nested elements, text chunks and their
// anchors, textLength, the runs of a textPath and the pen after it, the
// lines of a textArea (breaking at UAX #14 opportunities from
// stxlib::textlayout, measured through the provider), vertical text
// (writing-mode tb), the visual order of a chunk's or a line's runs of one
// bidi level (UAX #9 rule L2 over the levels the provider gives, with
// unicode-bidi's embeddings, overrides and isolates as explicit formatting
// characters), and SVG fonts (font, glyph, missing-glyph, hkern, vkern),
// which the reader places itself. The host supplies the rest through
// TextSource: the bidi levels of a paragraph, font selection and fallback
// (by language too), and shaping. A run reaches the provider as UTF-8
// after white-space handling, with the style below; the provider returns
// its outline in run-relative SVG coordinates (positive y down) and how
// far it moved the pen. Outlines are borrowed until the next call. The
// reader asks for the same runs, with the same styles, in each of its
// walks (two to five, by what the document holds), so a provider must
// answer a run the same way every time. No font or source text is
// retained in a drawing, and no new drawing-pack records are required.

// One character's moves and turn: the dx and dy before it, and its
// rotation in degrees when `rotated`. The reader applies the first
// character's dx and dy to the run's origin itself, so entry 0 carries
// only its rotation. In vertical text dy is along the line and dx across.
struct TextPosition final {
    float x{};
    float y{};
    float rotation{};
    bool rotated{};
};

// The baseline the run's glyphs stand on at its origin
// (dominant-baseline, alignment-baseline): the provider moves them by the
// face's metric for it.
enum class TextBaseline : std::uint8_t {
    alphabetic = 0,
    middle = 1,
    central = 2,
    hanging = 3,
    mathematical = 4,
    ideographic = 5,
    text_top = 6,
    text_bottom = 7,
};

// The lines drawn with a run (text-decoration), as bits of
// TextStyle::decoration.
inline constexpr std::uint8_t text_underline = 1U;
inline constexpr std::uint8_t text_overline = 2U;
inline constexpr std::uint8_t text_line_through = 4U;

struct TextStyle final {
    // One entry a character of the run, from its first to the last that
    // moves or turns; empty when none does. Borrowed while shaping.
    std::span<const TextPosition> positions{};
    std::string_view family{"sans-serif"};
    float size{16.0F};
    // Added after every character (letter-spacing, and textLength's share
    // with lengthAdjust="spacing").
    float spacing{};
    // Added after every space (word-spacing).
    float word_spacing{};
    // The horizontal scale of glyphs and advances (textLength with
    // lengthAdjust="spacingAndGlyphs"); 1 otherwise.
    float scale{1.0F};
    // How far the baseline is raised (baseline-shift, accumulated through
    // nested elements), in user units.
    float baseline_shift{};
    std::uint16_t weight{400};
    bool italic{};
    // The run's direction (direction: rtl, or the bidi level the reader
    // resolved). `ordered`: the reader has resolved the run's bidi (its
    // characters are one level), so the provider shapes it as one run in
    // that direction without an analysis of its own.
    bool rtl{};
    bool ordered{};
    // writing-mode tb: the line runs down, glyphs centred on a vertical
    // central baseline at the run's origin, the run's advance along y.
    // glyph-orientation-vertical as degrees (0, 90, 180, 270), or -1 for
    // auto (upright for full-width and ideographic characters, turned 90
    // degrees otherwise); glyph-orientation-horizontal as degrees.
    bool vertical{};
    std::int16_t vertical_orientation{-1};
    std::int16_t horizontal_orientation{};
    // The text's language (xml:lang or lang, a BCP 47 tag; empty for
    // none): shaping takes its language system, and fallback prefers the
    // faces drawn for it.
    std::string_view language{};
    // kerning: auto applies the face's kerning; a length turns it off (and
    // is added to spacing).
    bool kerning{true};
    TextBaseline alignment{TextBaseline::alphabetic};
    std::uint8_t decoration{};
    // A textPath run: the path data its glyphs follow (empty for straight
    // text) and that path's own transform; where the textPath starts on it
    // (startOffset, a fraction of its length when offset_fraction); and how
    // far along from there this run's pen stands (earlier runs, x on the
    // path, and the chunk's anchor), which may be negative.
    std::string_view path{};
    Map path_map{};
    float start_offset{};
    bool offset_fraction{};
    float path_advance{};
};

struct TextOutline final {
    std::span<const Verb> verbs{};
    std::span<const Point> points{};
    // How far the run moves the pen: along the line (glyph advances,
    // spacing and the dx of characters after the first, times scale) and
    // across it (the dy of characters after the first; in vertical text,
    // their dx).
    float advance{};
    float rise{};
    // The primary face's ascent and descent at the run's size, both
    // positive: the line height a textArea gives the run.
    float ascent{};
    float descent{};
    // The run's decoration lines as boxes in the run's own coordinates;
    // the reader draws them as one more path with the run's paint.
    std::span<const Box> lines{};
};

class TextSource {
public:
    virtual ~TextSource() = default;
    [[nodiscard]] virtual bool outline(std::string_view utf8, const TextStyle& style,
                                       TextOutline& result) noexcept = 0;
    // The embedding level (UAX #9) of each byte of `utf8`, a text chunk or
    // a textArea's text with base direction `rtl`, its explicit formatting
    // characters included (levels.size() == utf8.size()). The default
    // gives every byte the base level: no reordering.
    [[nodiscard]] virtual bool levels(std::string_view utf8, bool rtl, std::span<std::uint8_t> levels) noexcept {
        const std::uint8_t base = rtl ? 1U : 0U;
        static_cast<void>(utf8);
        for (std::uint8_t& level : levels) level = base;
        return true;
    }
    // A run the reader lays out and draws itself in one of the drawing's
    // SVG fonts (it never reaches outline()), so a provider that reports
    // whether a drawing has text counts it. The default does nothing.
    virtual void font_run(std::string_view utf8) noexcept { static_cast<void>(utf8); }
};

// Borrowed for every walk. An empty element selects the complete document;
// otherwise it is an id without the '#', or an element path from the root
// when it starts with '/': XPath's child steps, a name and its 1-based
// position among the siblings of that name ("/svg/g[2]/path", the position 1
// when left out). The selected subtree retains ancestor transforms, styles,
// clips and masks. Nothing beside it is walked: the drawing of an item is
// the same whatever the rest of the document holds.
struct ReadOptions final {
    TextSource* text{};
    std::string_view element{};
};

// Each a named refusal when exceeded (DESIGN.md, "Limits").
struct Limits final {
    std::size_t input_bytes{static_cast<std::size_t>(16) * 1024 * 1024};
    // XML element nesting.
    std::uint32_t depth{128U};
    std::uint32_t elements{100000U};
    // One attribute value or text node (a long path's `d`).
    std::size_t value_bytes{static_cast<std::size_t>(8) * 1024 * 1024};
    // Draws after `use` expansion; also bounds paths, paints, strokes,
    // clips and labels.
    std::uint32_t draws{262144U};
    std::uint32_t verbs{4000000U};
    std::uint32_t points{12000000U};
    std::uint32_t gradients{4096U};
    std::uint32_t slots{64U};
    std::uint32_t group_depth{64U};
    std::uint32_t use_depth{16U};
    std::uint32_t css_rules{4096U};
    std::uint32_t name_bytes{1024U * 1024U};
    // Elements visited by the walk, `use` instances counted each time.
    std::uint32_t visits{1048576U};
};

// Limits for an icon resource: far below a document's.
[[nodiscard]] constexpr Limits icon_limits() noexcept {
    Limits limits{};
    limits.input_bytes = static_cast<std::size_t>(1024) * 1024;
    limits.depth = 64U;
    limits.elements = 8192U;
    limits.value_bytes = static_cast<std::size_t>(512) * 1024;
    limits.draws = 8192U;
    limits.verbs = 262144U;
    limits.points = 786432U;
    limits.gradients = 256U;
    limits.slots = 32U;
    limits.group_depth = 32U;
    limits.use_depth = 8U;
    limits.css_rules = 512U;
    limits.name_bytes = 65536U;
    limits.visits = 65536U;
    return limits;
}

enum class ReadError : std::uint8_t {
    none = 0,
    invalid_limits = 1,
    input_too_large = 2,
    // The XML did not read (ReadFailure::xml_error says why).
    xml = 3,
    // The root element is not svg.
    not_svg = 4,
    // Nesting past Limits::depth, group_depth or the frame stack.
    depth_exceeded = 5,
    draws_exceeded = 6,
    verbs_exceeded = 7,
    points_exceeded = 8,
    gradients_exceeded = 9,
    slots_exceeded = 10,
    use_depth_exceeded = 11,
    reference_cycle = 12,
    css_rules_exceeded = 13,
    names_exceeded = 14,
    visits_exceeded = 15,
    // A caller block smaller than its step asked for, or misaligned.
    block_too_small = 16,
    // A step called out of order.
    misuse = 17,
    out_of_memory = 18,
    // The writing walk disagreed with the counting walk: a defect.
    internal = 19,
    missing_element = 20,
};

[[nodiscard]] std::string_view read_error_name(ReadError error) noexcept;

struct ReadFailure final {
    ReadError error{ReadError::none};
    // stxlib::xml::Error's value, with error == xml.
    std::uint8_t xml_error{0U};
    std::uint32_t line{0U};
    std::uint32_t column{0U};
};

// Caller blocks are aligned to this (stxlib::xml::storage_alignment).
inline constexpr std::size_t reader_block_alignment = 16U;

namespace detail {
// What parse() learns for sizing the work block.
struct Census final {
    std::size_t nodes{0U};
    std::size_t ids{0U};
    std::size_t rules{0U};
    std::size_t shapes{0U};
    std::size_t gradients{0U};
    std::size_t frames{0U};
    std::size_t path_verbs{0U};
    std::size_t path_points{0U};
    // Text: chunk widths, character places and the runs' scratch, the
    // textLength records, and the textArea segments with the line-break
    // classes of their runs.
    std::size_t chunks{};
    std::size_t positions{};
    std::size_t text_bytes{};
    std::size_t lengths{};
    std::size_t segments{};
    bool areas{};
    // Bidi: whether any text may need it (a byte past ASCII, direction,
    // unicode-bidi or writing-mode); the runs and their pieces of one level,
    // and the bytes of the longest paragraph text with its formatting
    // characters.
    bool bidi{};
    std::size_t parts{};
    std::size_t pieces{};
    std::size_t bidi_bytes{};
    // SVG fonts: font elements, their glyphs (missing-glyph included) and
    // kerning pairs.
    std::size_t fonts{};
    std::size_t glyphs{};
    std::size_t kerns{};
    // The entries of the kerning pairs' u1, u2, g1 and g2 lists.
    std::size_t kern_entries{};
    // Style memos, one a node a walk can visit more than once (inside an
    // element with an id or a mask), when a use or a mask revisits elements.
    std::size_t styles{};
};

struct ReaderTables;
} // namespace detail

class Reader final {
public:
    Reader() noexcept = default;
    explicit Reader(ReadOptions options) noexcept : options_(options) {}
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    Reader(Reader&&) = delete;
    Reader& operator=(Reader&&) = delete;
    ~Reader();

    // Step 1: the XML block for `svg` (0 when `svg` or `limits` is refused).
    [[nodiscard]] static std::size_t xml_block_bytes(std::span<const char> svg, const Limits& limits) noexcept;
    [[nodiscard]] ReadFailure parse(std::span<const char> svg, const Limits& limits,
                                    std::span<std::byte> xml_block) noexcept;

    // Step 2: the work block, known after parse.
    [[nodiscard]] std::size_t work_bytes() const noexcept;
    [[nodiscard]] ReadFailure inspect(std::span<std::byte> work_block) noexcept;

    // Step 3: the drawing block, known after inspect; the drawing it holds
    // opens with Drawing::open.
    [[nodiscard]] std::size_t drawing_bytes() const noexcept;
    [[nodiscard]] const Counts& counts() const noexcept { return counts_; }
    [[nodiscard]] ReadFailure write(std::span<std::byte> drawing_block) noexcept;

private:
    enum class Stage : std::uint8_t {
        fresh = 0,
        parsed = 1,
        inspected = 2,
        written = 3,
        failed = 4,
    };

    detail::Census census_{};
    ReadOptions options_{};
    Limits limits_{};
    Stage stage_{Stage::fresh};
    stxlib::xml::Storage* storage_{nullptr};
    stxlib::xml::Document* document_{nullptr};
    detail::ReaderTables* tables_{nullptr};
    std::size_t work_bytes_{0U};
    Counts counts_{};
};

class OwnedDrawing;

// The four steps with allocated blocks (freed before it returns, but for
// the drawing's).
[[nodiscard]] OwnedDrawing read_drawing(std::span<const char> svg, const Limits& limits = Limits{});
[[nodiscard]] OwnedDrawing read_drawing(std::span<const char> svg, const Limits& limits, ReadOptions options);

// A drawing in blocks it owns. drawing() views block_, so a move takes the
// view with the block and leaves the source empty (a default drawing):
// the defaulted move copied the view, and the source kept a drawing into
// the block it no longer owned (state-machine audit H4).
class OwnedDrawing final {
public:
    OwnedDrawing() noexcept = default;
    OwnedDrawing(OwnedDrawing&& other) noexcept
        : block_(std::move(other.block_)), drawing_(other.drawing_), failure_(other.failure_) {
        other.drawing_ = Drawing{};
        other.failure_ = ReadFailure{};
    }
    OwnedDrawing& operator=(OwnedDrawing&& other) noexcept {
        if (this == &other) return *this;
        block_ = std::move(other.block_);
        drawing_ = other.drawing_;
        failure_ = other.failure_;
        other.drawing_ = Drawing{};
        other.failure_ = ReadFailure{};
        return *this;
    }
    OwnedDrawing(const OwnedDrawing&) = delete;
    OwnedDrawing& operator=(const OwnedDrawing&) = delete;
    ~OwnedDrawing() = default;

    [[nodiscard]] const Drawing& drawing() const noexcept { return drawing_; }
    [[nodiscard]] const ReadFailure& failure() const noexcept { return failure_; }
    [[nodiscard]] bool succeeded() const noexcept { return failure_.error == ReadError::none; }

    // Takes a drawing block (a pack's entry, a block read from disk);
    // validated by Drawing::open.
    [[nodiscard]] static OwnedDrawing adopt(std::span<const std::byte> bytes, OpenError& error);

private:
    friend OwnedDrawing read_drawing(std::span<const char> svg, const Limits& limits, ReadOptions options);

    struct alignas(reader_block_alignment) Chunk final {
        std::byte bytes[reader_block_alignment];
    };

    std::unique_ptr<Chunk[]> block_{};
    Drawing drawing_{};
    ReadFailure failure_{};
};

} // namespace stx_svg
