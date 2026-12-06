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
// currentColor and var() paints, which become slots. Text, images,
// patterns, markers, masks and filters are skipped and counted (Q5 of
// DESIGN_OUTPUT_FIRST.md); animation and script are ignored by decision.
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

namespace stxlib::xml {
class Storage;
class Document;
} // namespace stxlib::xml

namespace stx_svg {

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
struct ReaderTables;
} // namespace detail

class Reader final {
public:
    Reader() noexcept = default;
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

// A drawing in blocks it owns.
class OwnedDrawing final {
public:
    OwnedDrawing() noexcept = default;
    OwnedDrawing(OwnedDrawing&&) noexcept = default;
    OwnedDrawing& operator=(OwnedDrawing&&) noexcept = default;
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
    friend OwnedDrawing read_drawing(std::span<const char> svg, const Limits& limits);

    struct alignas(reader_block_alignment) Chunk final {
        std::byte bytes[reader_block_alignment];
    };

    std::unique_ptr<Chunk[]> block_{};
    Drawing drawing_{};
    ReadFailure failure_{};
};

} // namespace stx_svg
