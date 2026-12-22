#pragma once

// The reader's value grammar (private): numbers, lengths, colours, paints,
// transforms, viewBox and preserveAspectRatio, as SVG 1.1, SVG Tiny 1.2 and
// the CSS colour forms real files use. Every function reads from a
// std::string_view it borrows for the call and allocates nothing.

#include "stx_svg/drawing.hpp"

#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace stx_svg::detail {

// A file's number as the tables' float: false when it is outside float's
// range (or not a number), where the conversion would be undefined. Every
// double the value grammar reads reaches a table through this, so a value
// out of range is skipped as invalid rather than failing the drawing.
[[nodiscard]] inline bool narrowed(const double value, float& result) noexcept {
    if (!(value >= -static_cast<double>(FLT_MAX) && value <= static_cast<double>(FLT_MAX))) return false;
    result = static_cast<float>(value);
    return true;
}

[[nodiscard]] bool is_space(char character) noexcept;
[[nodiscard]] std::string_view trimmed(std::string_view text) noexcept;
[[nodiscard]] bool equal_folded(std::string_view text, std::string_view lower) noexcept;
[[nodiscard]] bool starts_folded(std::string_view text, std::string_view lower) noexcept;

// Reads one number at `at` (white space and one comma before it skipped),
// advancing past it. False, with `at` unchanged, when none is there.
[[nodiscard]] bool read_number(std::string_view text, std::size_t& at, double& value) noexcept;
// A whole text that is one number (white space around it allowed).
[[nodiscard]] bool parse_number(std::string_view text, double& value) noexcept;
// A number or a percentage (a fraction: "50%" is 0.5), as offsets and
// opacities are written; clamped to [0, 1] by the caller.
[[nodiscard]] bool parse_fraction(std::string_view text, double& value) noexcept;
// Numbers separated by white space and commas, into `values`; `count` is
// how many the text held (it may exceed values.size(): the rest are
// counted, not stored). False on a stray character.
[[nodiscard]] bool parse_number_list(std::string_view text, std::span<double> values, std::size_t& count) noexcept;

enum class Unit : std::uint8_t {
    number = 0,
    px = 1,
    pt = 2,
    pc = 3,
    mm = 4,
    cm = 5,
    in = 6,
    em = 7,
    ex = 8,
    percent = 9,
};

struct Length final {
    double value{0.0};
    Unit unit{Unit::number};
};

// Which viewport length a percentage is of.
enum class Axis : std::uint8_t {
    x = 0,
    y = 1,
    diagonal = 2,
};

[[nodiscard]] bool parse_length(std::string_view text, Length& length) noexcept;
// A length in user units: a percentage of the viewport's width, height or
// normalized diagonal (SVG 1.1 7.10); em and ex of a 16px font, setting
// `font_relative`.
[[nodiscard]] double resolve_length(const Length& length, float viewport_width, float viewport_height, Axis axis,
                                    bool& font_relative) noexcept;

// A colour: #rgb, #rgba, #rrggbb, #rrggbbaa, rgb(), rgba(), hsl(), hsla()
// (comma or space forms, numbers or percentages, an optional alpha), the
// 148 CSS names and transparent. An ICC colour after it is ignored.
[[nodiscard]] bool parse_colour(std::string_view text, Colour& colour) noexcept;

enum class PaintSpecKind : std::uint8_t {
    none = 0,
    colour = 1,
    current_colour = 2,
    // var(--name[, fallback]): `reference` is the name without its dashes.
    variable = 3,
    // url(#id) [fallback]: `reference` is the id.
    url = 4,
};

// What a fill, stroke, stop-color or solid-color value says, before it is
// resolved against the document. A fallback (after url() or inside var())
// is none, a colour or currentColor.
struct PaintSpec final {
    PaintSpecKind kind{PaintSpecKind::none};
    Colour colour{};
    std::string_view reference{};
    PaintSpecKind fallback_kind{PaintSpecKind::none};
    Colour fallback{};
};

enum class PaintParse : std::uint8_t {
    parsed = 0,
    inherit = 1,
    invalid = 2,
};

[[nodiscard]] PaintParse parse_paint(std::string_view text, PaintSpec& paint) noexcept;

// A transform list (matrix, translate, scale, rotate, skewX, skewY) as one
// map. False on any error, the map then the identity.
[[nodiscard]] bool parse_transform(std::string_view text, Map& map) noexcept;

// "x y width height", width and height positive.
[[nodiscard]] bool parse_view_box(std::string_view text, Box& box) noexcept;

// preserveAspectRatio ("defer" ignored).
[[nodiscard]] bool parse_aspect(std::string_view text, Align& align, bool& slice) noexcept;

// url(#id) as clip-path, mask, filter and href use it (href without url()).
[[nodiscard]] bool parse_url(std::string_view text, std::string_view& id) noexcept;
[[nodiscard]] bool parse_href(std::string_view text, std::string_view& id) noexcept;

// The map placing a viewBox in a viewport (x, y, width, height), as
// frame_map does for the root.
[[nodiscard]] Map viewport_map(const Box& view_box, Align align, bool slice, float x, float y, float width,
                               float height) noexcept;

// Rotation and scale helpers for boxes widened by a stroke.
[[nodiscard]] float map_scale(const Map& map) noexcept;
[[nodiscard]] bool same_map(const Map& left, const Map& right) noexcept;

} // namespace stx_svg::detail
