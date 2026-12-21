#pragma once

// The reader's style (private): computed values of the properties the
// drawing uses, the declarations that set them, and <style> rules with
// simple selectors. The cascade, lowest first: presentation attributes,
// matching rules by specificity then order, the style attribute (CSS 2.1
// 6.4.4; SVG 1.1 6.4). `!important` is read and ignored.

#include "stx_svg/reader.hpp"

#include "values.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace stx_svg::detail {

inline constexpr std::size_t rule_classes = 4U;

// Properties a child inherits.
struct InheritedStyle final {
    // What a text run hands its provider, and the text properties only the
    // reader reads: text-anchor and text-align as fractions of a chunk's or
    // a line's width (start 0, middle 0.5, end 1), display-align as a
    // fraction of a textArea's free height, line-increment (0 for auto),
    // and xml:space.
    TextStyle text{};
    float anchor{};
    float text_align{};
    float display_align{};
    float line_increment{};
    bool preserve{};
    // kerning as a length (0 for auto), added to the run's spacing.
    float kerning{};
    PaintSpec fill{PaintSpecKind::colour, Colour{0U, 0U, 0U, 255U}, {}, PaintSpecKind::none, Colour{}};
    PaintSpec stroke{};
    float fill_opacity{1.0F};
    float stroke_opacity{1.0F};
    Length stroke_width{1.0, Unit::number};
    float miter_limit{4.0F};
    LineCap cap{LineCap::butt};
    LineJoin join{LineJoin::miter};
    FillRule fill_rule{FillRule::nonzero};
    FillRule clip_rule{FillRule::nonzero};
    // 0 for none; past maximum_dashes, `dash_overflow`.
    std::uint8_t dash_count{0U};
    bool dash_overflow{false};
    std::array<Length, maximum_dashes> dashes{};
    Length dash_offset{};
    Colour color{0U, 0U, 0U, 255U};
    bool visible{true};
};

// Properties that are not inherited.
struct OwnStyle final {
    float opacity{1.0F};
    bool displayed{true};
    std::string_view clip_path{};
    // mask=url(#id): the mask element's id; empty for none.
    std::string_view mask{};
    bool filtered{false};
    bool non_scaling{false};
    bool blended{false};
    bool markers{false};
    // alignment-baseline, which is not inherited: the baseline of this
    // element's own runs when set.
    bool has_alignment{false};
    TextBaseline alignment{TextBaseline::alphabetic};
    // unicode-bidi: 0 normal, 1 embed, 2 bidi-override, 3 isolate,
    // 4 isolate-override, 5 plaintext.
    std::uint8_t unicode_bidi{0U};
    PaintSpec stop_color{PaintSpecKind::colour, Colour{0U, 0U, 0U, 255U}, {}, PaintSpecKind::none, Colour{}};
    float stop_opacity{1.0F};
    PaintSpec solid_color{PaintSpecKind::colour, Colour{0U, 0U, 0U, 255U}, {}, PaintSpecKind::none, Colour{}};
    float solid_opacity{1.0F};
};

struct Style final {
    InheritedStyle in{};
    OwnStyle own{};
};

// Whether two styles are the same in every property, floats compared by
// their bits and borrowed text by address, so a style computed under one
// can stand for one computed under the other.
[[nodiscard]] bool same_style(const Style& left, const Style& right) noexcept;

// The child's style before its own declarations: its parent's inherited
// properties, initial values for the rest.
[[nodiscard]] Style inherit_from(const Style& parent) noexcept;

// Applies one declaration. Unknown properties are ignored; a value that
// does not parse leaves the property as it was and counts invalid_value.
// `presentation` is true for an attribute (which does not take `inherit`
// differently, but ignores names that are not presentation attributes).
void apply_declaration(Style& style, const Style& parent, std::string_view name, std::string_view value,
                       Diagnostics& diagnostics) noexcept;

// Applies "name: value; ..." in order.
void apply_declarations(Style& style, const Style& parent, std::string_view block, Diagnostics& diagnostics) noexcept;

// Whether an attribute name is a property's presentation attribute.
[[nodiscard]] bool is_presentation_attribute(std::string_view name) noexcept;

enum class RuleBucket : std::uint8_t {
    id = 0,
    class_name = 1,
    type = 2,
    universal = 3,
};

// One compound selector with its declarations.
struct Rule final {
    RuleBucket bucket{RuleBucket::universal};
    // The bucket's key: the id, the first class, or the type.
    std::string_view key{};
    std::string_view type{};
    std::string_view id{};
    std::array<std::string_view, rule_classes> classes{};
    std::uint8_t class_count{0U};
    std::uint32_t specificity{0U};
    std::uint32_t order{0U};
    std::string_view block{};
};

// Reads the rules of one <style> text into `rules` from `count` on,
// advancing `count` for every rule found (past rules.size() they are
// counted, not stored). Unsupported selectors and at-rules count
// unsupported_selector.
void read_rules(std::string_view css, std::span<Rule> rules, std::size_t& count, Diagnostics& diagnostics) noexcept;

// Sorts rules by bucket and key for match().
void sort_rules(std::span<Rule> rules) noexcept;

inline constexpr std::size_t maximum_matches = 64U;

// The rules matching an element (its type, id and class attribute), in
// cascade order (specificity, then order), into `matches`; returns how many
// (at most maximum_matches; further matches are dropped and counted).
[[nodiscard]] std::size_t match_rules(std::span<const Rule> rules, std::string_view type, std::string_view id,
                                      std::string_view classes, std::array<std::uint32_t, maximum_matches>& matches,
                                      Diagnostics& diagnostics) noexcept;

void count_skipped(Diagnostics& diagnostics, Skipped kind) noexcept;

} // namespace stx_svg::detail
