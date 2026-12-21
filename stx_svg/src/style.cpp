// The reader's style (style.hpp).

#include "style.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace stx_svg::detail {

namespace {

constexpr std::array<std::string_view, 53> presentation_names{
    "font-family", "font-size", "font-weight", "font-style", "letter-spacing", "word-spacing",
    "text-anchor", "direction", "xml:space", "white-space", "font", "baseline-shift",
    "dominant-baseline", "alignment-baseline", "text-decoration", "text-align", "display-align",
    "line-increment", "writing-mode", "glyph-orientation-vertical", "glyph-orientation-horizontal",
    "unicode-bidi", "kerning",
    "clip-path",        "clip-rule",        "color",           "display",           "fill",
    "fill-opacity",     "fill-rule",        "filter",          "marker-end",        "marker-mid",
    "marker-start",     "mask",             "mix-blend-mode",  "opacity",           "solid-color",
    "solid-opacity",    "stop-color",       "stop-opacity",    "stroke",            "stroke-dasharray",
    "stroke-dashoffset", "stroke-linecap",  "stroke-linejoin", "stroke-miterlimit", "stroke-opacity",
    "stroke-width",     "vector-effect",    "visibility",      "isolation",         "marker"};

// Attribute names are case sensitive. Index the closed vocabulary at
// compile time (512 buckets and the multiplier 23 hold these 53 names
// apart; complete() proves it). The equality check is still required for
// arbitrary XML.
inline constexpr std::size_t presentation_buckets = 512U;
using PresentationIndex = std::array<std::uint8_t, presentation_buckets>;
constexpr std::size_t bucket(std::string_view name) noexcept {
    std::size_t key = name.size();
    for (char c : name) {
        key = ((key * 23U) ^ static_cast<unsigned char>(c)) & (presentation_buckets - 1U);
    }
    return key;
}

constexpr PresentationIndex presentation_index() noexcept {
    PresentationIndex result{};
    for (std::size_t i = 0; i < presentation_names.size(); ++i) {
        result[bucket(presentation_names[i])] = static_cast<std::uint8_t>(i + 1);
    }
    return result;
}
constexpr PresentationIndex indexed = presentation_index();
constexpr bool complete() noexcept {
    for (std::size_t i = 0; i < presentation_names.size(); ++i) {
        if (indexed[bucket(presentation_names[i])] != i + 1) { return false; }
    }
    return true;
}
static_assert(complete());

bool read_opacity(const std::string_view value, float& opacity) noexcept {
    double number = 0.0;
    if (!parse_fraction(value, number)) return false;
    if (number < 0.0) number = 0.0;
    if (number > 1.0) number = 1.0;
    opacity = static_cast<float>(number);
    return true;
}

bool read_rule(const std::string_view value, FillRule& rule) noexcept {
    if (value == "nonzero") {
        rule = FillRule::nonzero;
        return true;
    }
    if (value == "evenodd") {
        rule = FillRule::even_odd;
        return true;
    }
    return false;
}

bool read_dashes(const std::string_view value, InheritedStyle& in) noexcept {
    if (value == "none") {
        in.dash_count = 0U;
        in.dash_overflow = false;
        return true;
    }
    // Lengths separated by white space and commas; an odd list repeats.
    std::array<Length, maximum_dashes> lengths{};
    std::size_t count = 0U;
    std::size_t at = 0U;
    bool overflow = false;
    double total = 0.0;
    while (at < value.size()) {
        while (at < value.size() && (is_space(value[at]) || value[at] == ',')) ++at;
        if (at >= value.size()) break;
        std::size_t end = at;
        while (end < value.size() && !is_space(value[end]) && value[end] != ',') ++end;
        Length length{};
        if (!parse_length(value.substr(at, end - at), length) || length.value < 0.0) return false;
        if (count < lengths.size()) {
            lengths[count] = length;
        } else {
            overflow = true;
        }
        total += length.value;
        ++count;
        at = end;
    }
    if (count == 0U) return false;
    if ((count % 2U) != 0U) {
        if (count * 2U > maximum_dashes) {
            overflow = true;
        } else {
            for (std::size_t index = 0U; index < count; ++index) lengths[count + index] = lengths[index];
            count *= 2U;
        }
    }
    in.dash_overflow = overflow;
    // All zero is a solid stroke (SVG 1.1 11.4).
    in.dash_count = overflow || !(total > 0.0) ? 0U : static_cast<std::uint8_t>(count);
    in.dashes = lengths;
    return true;
}

bool is_selector_name_character(const char character) noexcept {
    const bool result = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                        (character >= '0' && character <= '9') || character == '-' || character == '_' ||
                        static_cast<unsigned char>(character) >= 0x80U;
    return result;
}

// One compound selector: [type|*] then .class and #id parts.
bool read_selector(const std::string_view text, Rule& rule) noexcept {
    const std::string_view selector = trimmed(text);
    if (selector.empty()) return false;
    std::size_t at = 0U;
    std::uint32_t ids = 0U;
    std::uint32_t classes = 0U;
    std::uint32_t types = 0U;
    if (selector[0] == '*') {
        at = 1U;
    } else if (is_selector_name_character(selector[0])) {
        while (at < selector.size() && is_selector_name_character(selector[at])) ++at;
        rule.type = selector.substr(0U, at);
        types = 1U;
    }
    while (at < selector.size()) {
        const char marker = selector[at];
        if (marker != '.' && marker != '#') return false;
        ++at;
        const std::size_t start = at;
        while (at < selector.size() && is_selector_name_character(selector[at])) ++at;
        if (at == start) return false;
        const std::string_view name = selector.substr(start, at - start);
        if (marker == '#') {
            if (ids != 0U) return false;
            rule.id = name;
            ++ids;
        } else {
            if (rule.class_count >= rule_classes) return false;
            rule.classes[rule.class_count] = name;
            ++rule.class_count;
            ++classes;
        }
    }
    rule.specificity = ids * 65536U + classes * 256U + types;
    if (!rule.id.empty()) {
        rule.bucket = RuleBucket::id;
        rule.key = rule.id;
    } else if (rule.class_count != 0U) {
        rule.bucket = RuleBucket::class_name;
        rule.key = rule.classes[0];
    } else if (!rule.type.empty()) {
        rule.bucket = RuleBucket::type;
        rule.key = rule.type;
    } else {
        rule.bucket = RuleBucket::universal;
    }
    return true;
}

// Skips white space and comments.
void skip_css_space(const std::string_view css, std::size_t& at) noexcept {
    while (at < css.size()) {
        if (is_space(css[at])) {
            ++at;
            continue;
        }
        if (css[at] == '/' && at + 1U < css.size() && css[at + 1U] == '*') {
            const std::size_t end = css.find("*/", at + 2U);
            at = end == std::string_view::npos ? css.size() : end + 2U;
            continue;
        }
        // HTML comment delimiters may wrap a style sheet.
        if (css.substr(at, 4U) == "<!--") {
            at += 4U;
            continue;
        }
        if (css.substr(at, 3U) == "-->") {
            at += 3U;
            continue;
        }
        break;
    }
}

// The end of a {...} block that starts at `open` (its matching brace), or
// the text's end.
std::size_t block_end(const std::string_view css, const std::size_t open) noexcept {
    std::size_t depth = 0U;
    std::size_t at = open;
    while (at < css.size()) {
        if (css[at] == '{') ++depth;
        if (css[at] == '}') {
            --depth;
            if (depth == 0U) return at;
        }
        ++at;
    }
    return css.size();
}

bool has_word(const std::string_view words, const std::string_view word) noexcept {
    std::size_t at = 0U;
    while (at < words.size()) {
        while (at < words.size() && is_space(words[at])) ++at;
        std::size_t end = at;
        while (end < words.size() && !is_space(words[end])) ++end;
        if (end > at && words.substr(at, end - at) == word) return true;
        at = end;
    }
    return false;
}

bool rule_matches(const Rule& rule, const std::string_view type, const std::string_view id,
                  const std::string_view classes) noexcept {
    if (!rule.type.empty() && rule.type != type) return false;
    if (!rule.id.empty() && rule.id != id) return false;
    for (std::size_t index = 0U; index < rule.class_count; ++index) {
        if (!has_word(classes, rule.classes[index])) return false;
    }
    return true;
}

struct RuleOrder final {
    bool operator()(const Rule& left, const Rule& right) const noexcept {
        if (left.bucket != right.bucket) return left.bucket < right.bucket;
        if (left.key != right.key) return left.key < right.key;
        return left.order < right.order;
    }
};

// Rules of `bucket` and `key`: the first index at or after them.
std::size_t first_rule(const std::span<const Rule> rules, const RuleBucket bucket, const std::string_view key) noexcept {
    std::size_t low = 0U;
    std::size_t high = rules.size();
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2U;
        const Rule& rule = rules[middle];
        const bool before = rule.bucket < bucket || (rule.bucket == bucket && rule.key < key);
        if (before) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return low;
}

void add_matches(const std::span<const Rule> rules, const RuleBucket bucket, const std::string_view key,
                 const std::string_view type, const std::string_view id, const std::string_view classes,
                 std::array<std::uint32_t, maximum_matches>& matches, std::size_t& count, bool& dropped) noexcept {
    std::size_t index = first_rule(rules, bucket, key);
    while (index < rules.size() && rules[index].bucket == bucket && rules[index].key == key) {
        if (rule_matches(rules[index], type, id, classes)) {
            bool seen = false;
            for (std::size_t earlier = 0U; earlier < count; ++earlier) {
                if (matches[earlier] == index) seen = true;
            }
            if (!seen) {
                if (count < matches.size()) {
                    matches[count] = static_cast<std::uint32_t>(index);
                    ++count;
                } else {
                    dropped = true;
                }
            }
        }
        ++index;
    }
}

struct SizeKeyword final {
    std::string_view name;
    float pixels;
};

// CSS 2.1's absolute sizes for a 16px medium.
constexpr std::array<SizeKeyword, 7> size_keywords{{
    {"xx-small", 9.0F}, {"x-small", 10.0F}, {"small", 13.0F}, {"medium", 16.0F},
    {"large", 18.0F}, {"x-large", 24.0F}, {"xx-large", 32.0F},
}};

// font-size: a length (em, ex and percentages of the parent's size), an
// absolute keyword, or larger and smaller (a step of 1.2).
bool read_font_size(const std::string_view value, const float parent_size, float& size) noexcept {
    for (const SizeKeyword& keyword : size_keywords) {
        if (value == keyword.name) {
            size = keyword.pixels;
            return true;
        }
    }
    if (value == "larger" || value == "smaller") {
        const float stepped = value == "larger" ? parent_size * 1.2F : parent_size / 1.2F;
        size = stepped;
        return true;
    }
    Length length{};
    if (!parse_length(value, length)) return false;
    const double em = static_cast<double>(parent_size);
    bool relative = false;
    const double pixels = length.unit == Unit::em ? length.value * em :
        length.unit == Unit::ex ? length.value * em * 0.5 :
        length.unit == Unit::percent ? length.value * em / 100.0 :
        resolve_length(length, parent_size, parent_size, Axis::x, relative);
    if (!(pixels >= 0.0 && pixels <= 16384.0)) return false;
    size = static_cast<float>(pixels);
    return true;
}

// font-weight: a number from 1 to 1000, normal, bold, or bolder and
// lighter than the parent's (CSS Fonts 3's table).
bool read_font_weight(const std::string_view value, const std::uint16_t parent_weight,
                      std::uint16_t& weight) noexcept {
    double number = 0.0;
    if (value == "normal") {
        weight = 400U;
    } else if (value == "bold") {
        weight = 700U;
    } else if (value == "bolder") {
        const unsigned int bolder = parent_weight < 350U ? 400U : parent_weight < 550U ? 700U : 900U;
        weight = static_cast<std::uint16_t>(bolder);
    } else if (value == "lighter") {
        const unsigned int lighter = parent_weight < 550U ? 100U : parent_weight < 750U ? 400U : 700U;
        weight = static_cast<std::uint16_t>(lighter);
    } else if (parse_number(value, number) && number >= 1.0 && number <= 1000.0) {
        weight = static_cast<std::uint16_t>(number);
    } else {
        return false;
    }
    return true;
}

bool read_font_style(const std::string_view value, bool& italic) noexcept {
    if (value != "normal" && value != "italic" && value != "oblique") return false;
    italic = value != "normal";
    return true;
}

struct BaselineKeyword final {
    std::string_view name;
    TextBaseline baseline;
};

// dominant-baseline and alignment-baseline (SVG 1.1 10.9.2, with CSS
// Inline 3's names); auto, baseline and the SVG 1.1 table keywords are the
// alphabetic baseline.
constexpr std::array<BaselineKeyword, 17> baseline_keywords{{
    {"auto", TextBaseline::alphabetic}, {"baseline", TextBaseline::alphabetic},
    {"alphabetic", TextBaseline::alphabetic}, {"use-script", TextBaseline::alphabetic},
    {"no-change", TextBaseline::alphabetic}, {"reset-size", TextBaseline::alphabetic},
    {"middle", TextBaseline::middle}, {"central", TextBaseline::central},
    {"hanging", TextBaseline::hanging}, {"mathematical", TextBaseline::mathematical},
    {"ideographic", TextBaseline::ideographic}, {"text-before-edge", TextBaseline::text_top},
    {"before-edge", TextBaseline::text_top}, {"text-top", TextBaseline::text_top},
    {"text-after-edge", TextBaseline::text_bottom}, {"after-edge", TextBaseline::text_bottom},
    {"text-bottom", TextBaseline::text_bottom},
}};

bool read_baseline(const std::string_view value, TextBaseline& baseline) noexcept {
    for (const BaselineKeyword& keyword : baseline_keywords) {
        if (value == keyword.name) {
            baseline = keyword.baseline;
            return true;
        }
    }
    return false;
}

// text-decoration: none, or any of underline, overline and line-through
// (blink is read and not drawn). Decorations reach descendants and add
// up; a descendant cannot take one away (CSS 2.1 16.3.1).
bool read_decoration(const std::string_view value, std::uint8_t& bits) noexcept {
    bits = 0U;
    if (value == "none") return true;
    std::size_t at = 0U;
    while (at < value.size()) {
        while (at < value.size() && is_space(value[at])) ++at;
        if (at >= value.size()) break;
        std::size_t end = at;
        while (end < value.size() && !is_space(value[end])) ++end;
        const std::string_view word = value.substr(at, end - at);
        if (word == "underline") {
            bits = static_cast<std::uint8_t>(bits | text_underline);
        } else if (word == "overline") {
            bits = static_cast<std::uint8_t>(bits | text_overline);
        } else if (word == "line-through") {
            bits = static_cast<std::uint8_t>(bits | text_line_through);
        } else if (word != "blink") {
            return false;
        }
        at = end;
    }
    return true;
}

// The font shorthand: [style] [variant] [weight] size[/line-height]
// family. What it leaves out returns to its initial value. A bare number
// is a weight (a size has a unit).
bool read_font_shorthand(const std::string_view value, const Style& parent, InheritedStyle& in) noexcept {
    bool italic = false;
    std::uint16_t weight = 400U;
    std::size_t at = 0U;
    while (at < value.size()) {
        while (at < value.size() && is_space(value[at])) ++at;
        std::size_t end = at;
        while (end < value.size() && !is_space(value[end])) ++end;
        const std::string_view word = value.substr(at, end - at);
        if (word.empty()) return false;
        at = end;
        double number = 0.0;
        if (word == "normal" || word == "small-caps" || read_font_style(word, italic)) continue;
        if (word == "bold" || word == "bolder" || word == "lighter" || parse_number(word, number)) {
            if (!read_font_weight(word, parent.in.text.weight, weight)) return false;
            continue;
        }
        const std::size_t slash = word.find('/');
        const std::string_view size_word = slash == std::string_view::npos ? word : word.substr(0U, slash);
        float size = in.text.size;
        if (!read_font_size(size_word, parent.in.text.size, size)) return false;
        const std::string_view family = trimmed(value.substr(end));
        if (family.empty()) return false;
        in.text.size = size;
        in.text.family = family;
        in.text.italic = italic;
        in.text.weight = weight;
        return true;
    }
    return false;
}

// A glyph orientation: 0, 90, 180 or 270 degrees (deg or no unit), or
// auto (-1) where `automatic` allows it.
bool read_orientation(const std::string_view value, const bool automatic, std::int16_t& orientation) noexcept {
    if (value == "auto") {
        if (automatic) orientation = -1;
        return automatic;
    }
    std::string_view number = value;
    if (number.size() > 3U && number.substr(number.size() - 3U) == "deg") number = number.substr(0U, number.size() - 3U);
    double angle = 0.0;
    if (!parse_number(number, angle)) return false;
    const double turned = std::fmod(std::fmod(angle, 360.0) + 360.0, 360.0);
    if (turned != 0.0 && turned != 90.0 && turned != 180.0 && turned != 270.0) return false;
    orientation = static_cast<std::int16_t>(turned);
    return true;
}

// The text properties; false for any other name. `valid` false for a value
// that does not parse.
bool apply_text_declaration(Style& style, const Style& parent, const std::string_view name,
                            const std::string_view value, const bool inherit, bool& valid) noexcept {
    InheritedStyle& in = style.in;
    if (name == "font-family") {
        in.text.family = inherit ? parent.in.text.family : value;
    } else if (name == "font-size") {
        valid = inherit ? (in.text.size = parent.in.text.size, true) :
                          read_font_size(value, parent.in.text.size, in.text.size);
    } else if (name == "letter-spacing" || name == "word-spacing") {
        const bool letters = name == "letter-spacing";
        float& field = letters ? in.text.spacing : in.text.word_spacing;
        if (inherit) {
            field = letters ? parent.in.text.spacing : parent.in.text.word_spacing;
        } else if (value == "normal") {
            field = 0.0F;
        } else {
            Length length{};
            valid = parse_length(value, length);
            if (valid) {
                const double em = static_cast<double>(in.text.size);
                bool relative = false;
                const double pixels = length.unit == Unit::em ? length.value * em :
                    length.unit == Unit::ex ? length.value * em * 0.5 :
                    resolve_length(length, in.text.size, in.text.size, Axis::x, relative);
                valid = pixels >= -16384.0 && pixels <= 16384.0;
                if (valid) { field = static_cast<float>(pixels); }
            }
        }
    } else if (name == "font-weight") {
        valid = inherit ? (in.text.weight = parent.in.text.weight, true) :
                          read_font_weight(value, parent.in.text.weight, in.text.weight);
    } else if (name == "font-style") {
        valid = inherit ? (in.text.italic = parent.in.text.italic, true) : read_font_style(value, in.text.italic);
    } else if (name == "font") {
        if (inherit) {
            in.text.family = parent.in.text.family;
            in.text.size = parent.in.text.size;
            in.text.weight = parent.in.text.weight;
            in.text.italic = parent.in.text.italic;
        } else {
            valid = read_font_shorthand(value, parent, in);
        }
    } else if (name == "text-anchor") {
        valid = inherit || value == "start" || value == "middle" || value == "end";
        if (valid) {
            in.anchor = inherit ? parent.in.anchor : value == "middle" ? 0.5F : value == "end" ? 1.0F : 0.0F;
        }
    } else if (name == "text-align") {
        valid = inherit || value == "start" || value == "center" || value == "end";
        if (valid) {
            in.text_align = inherit ? parent.in.text_align : value == "center" ? 0.5F : value == "end" ? 1.0F : 0.0F;
        }
    } else if (name == "display-align") {
        valid = inherit || value == "auto" || value == "before" || value == "center" || value == "after";
        if (valid) {
            in.display_align = inherit ? parent.in.display_align : value == "center" ? 0.5F :
                                                                   value == "after" ? 1.0F : 0.0F;
        }
    } else if (name == "line-increment") {
        double increment = 0.0;
        if (inherit) {
            in.line_increment = parent.in.line_increment;
        } else if (value == "auto") {
            in.line_increment = 0.0F;
        } else if (parse_number(value, increment) && increment >= 0.0 && increment <= 16384.0) {
            in.line_increment = static_cast<float>(increment);
        } else {
            valid = false;
        }
    } else if (name == "direction") {
        valid = inherit || value == "ltr" || value == "rtl";
        if (valid) { in.text.rtl = inherit ? parent.in.text.rtl : value == "rtl"; }
    } else if (name == "writing-mode") {
        // lr-tb and lr run left to right, rl-tb and rl right to left (as
        // direction: rtl), tb-rl and tb down.
        valid = inherit || value == "lr-tb" || value == "lr" || value == "rl-tb" || value == "rl" ||
                value == "tb-rl" || value == "tb" || value == "horizontal-tb" || value == "vertical-rl" ||
                value == "vertical-lr";
        if (valid && inherit) {
            in.text.vertical = parent.in.text.vertical;
        } else if (valid) {
            in.text.vertical = value == "tb-rl" || value == "tb" || value == "vertical-rl" || value == "vertical-lr";
            if (value == "rl-tb" || value == "rl") in.text.rtl = true;
        }
    } else if (name == "glyph-orientation-vertical") {
        valid = inherit ? (in.text.vertical_orientation = parent.in.text.vertical_orientation, true) :
                          read_orientation(value, true, in.text.vertical_orientation);
    } else if (name == "glyph-orientation-horizontal") {
        valid = inherit ? (in.text.horizontal_orientation = parent.in.text.horizontal_orientation, true) :
                          read_orientation(value, false, in.text.horizontal_orientation);
    } else if (name == "unicode-bidi") {
        // Not inherited: the element's own embedding (0 normal, then
        // embed, bidi-override, isolate, isolate-override, plaintext).
        valid = inherit || value == "normal" || value == "embed" || value == "bidi-override" ||
                value == "isolate" || value == "isolate-override" || value == "plaintext";
        if (valid) {
            const unsigned int kind = inherit ? parent.own.unicode_bidi : value == "embed" ? 1U :
                                      value == "bidi-override" ? 2U : value == "isolate" ? 3U :
                                      value == "isolate-override" ? 4U : value == "plaintext" ? 5U : 0U;
            style.own.unicode_bidi = static_cast<std::uint8_t>(kind);
        }
    } else if (name == "kerning") {
        Length length{};
        if (inherit) {
            in.text.kerning = parent.in.text.kerning;
            in.kerning = parent.in.kerning;
        } else if (value == "auto") {
            in.text.kerning = true;
            in.kerning = 0.0F;
        } else if (parse_length(value, length) && length.unit != Unit::percent) {
            const double em = static_cast<double>(in.text.size);
            bool relative = false;
            const double pixels = length.unit == Unit::em ? length.value * em :
                length.unit == Unit::ex ? length.value * em * 0.5 :
                resolve_length(length, in.text.size, in.text.size, Axis::x, relative);
            valid = pixels >= -16384.0 && pixels <= 16384.0;
            if (valid) {
                in.text.kerning = false;
                in.kerning = static_cast<float>(pixels);
            }
        } else {
            valid = false;
        }
    } else if (name == "xml:space" || name == "white-space") {
        in.preserve = inherit ? parent.in.preserve : value == "preserve" || value == "pre";
    } else if (name == "baseline-shift") {
        // Up is positive; each element shifts from its parent's baseline.
        const float base = parent.in.text.baseline_shift;
        const double em = static_cast<double>(in.text.size);
        Length length{};
        if (inherit || value == "baseline") {
            in.text.baseline_shift = base;
        } else if (value == "sub") {
            in.text.baseline_shift = base - static_cast<float>(em * 0.2);
        } else if (value == "super") {
            in.text.baseline_shift = base + static_cast<float>(em / 3.0);
        } else if (parse_length(value, length)) {
            bool relative = false;
            // A percentage is of the line height, the font size in SVG.
            const double shift = length.unit == Unit::em ? length.value * em :
                length.unit == Unit::ex ? length.value * em * 0.5 :
                length.unit == Unit::percent ? length.value * em / 100.0 :
                resolve_length(length, in.text.size, in.text.size, Axis::y, relative);
            valid = shift >= -16384.0 && shift <= 16384.0;
            if (valid) { in.text.baseline_shift = base + static_cast<float>(shift); }
        } else {
            valid = false;
        }
    } else if (name == "dominant-baseline") {
        valid = inherit ? (in.text.alignment = parent.in.text.alignment, true) :
                          read_baseline(value, in.text.alignment);
    } else if (name == "alignment-baseline") {
        TextBaseline baseline = TextBaseline::alphabetic;
        valid = inherit || read_baseline(value, baseline);
        if (valid) {
            style.own.has_alignment = !inherit;
            style.own.alignment = baseline;
        }
    } else if (name == "text-decoration") {
        std::uint8_t bits = 0U;
        valid = inherit || read_decoration(value, bits);
        if (valid) { in.text.decoration = static_cast<std::uint8_t>(parent.in.text.decoration | bits); }
    } else {
        return false;
    }
    return true;
}

} // namespace

void count_skipped(Diagnostics& diagnostics, const Skipped kind) noexcept {
    std::uint32_t& count = diagnostics.counts[static_cast<std::size_t>(kind)];
    if (count != 0xFFFFFFFFU) ++count;
}

namespace {

bool same_bits(const float left, const float right) noexcept {
    const bool result = std::bit_cast<std::uint32_t>(left) == std::bit_cast<std::uint32_t>(right);
    return result;
}

bool same_bits(const double left, const double right) noexcept {
    const bool result = std::bit_cast<std::uint64_t>(left) == std::bit_cast<std::uint64_t>(right);
    return result;
}

bool same_view(const std::string_view left, const std::string_view right) noexcept {
    const bool result = left.data() == right.data() && left.size() == right.size();
    return result;
}

bool same_colour(const Colour& left, const Colour& right) noexcept {
    const bool result = left.red == right.red && left.green == right.green && left.blue == right.blue &&
                        left.alpha == right.alpha;
    return result;
}

bool same_length(const Length& left, const Length& right) noexcept {
    const bool result = same_bits(left.value, right.value) && left.unit == right.unit;
    return result;
}

bool same_paint(const PaintSpec& left, const PaintSpec& right) noexcept {
    const bool result = left.kind == right.kind && same_colour(left.colour, right.colour) &&
                        same_view(left.reference, right.reference) && left.fallback_kind == right.fallback_kind &&
                        same_colour(left.fallback, right.fallback);
    return result;
}

bool same_map_bits(const Map& left, const Map& right) noexcept {
    const bool result = same_bits(left.a, right.a) && same_bits(left.b, right.b) && same_bits(left.c, right.c) &&
                        same_bits(left.d, right.d) && same_bits(left.e, right.e) && same_bits(left.f, right.f);
    return result;
}

bool same_text(const TextStyle& left, const TextStyle& right) noexcept {
    const bool result =
        left.positions.data() == right.positions.data() && left.positions.size() == right.positions.size() &&
        same_view(left.family, right.family) && same_bits(left.size, right.size) &&
        same_bits(left.spacing, right.spacing) && same_bits(left.word_spacing, right.word_spacing) &&
        same_bits(left.scale, right.scale) && same_bits(left.baseline_shift, right.baseline_shift) &&
        left.weight == right.weight && left.italic == right.italic && left.rtl == right.rtl &&
        left.ordered == right.ordered && left.vertical == right.vertical &&
        left.vertical_orientation == right.vertical_orientation &&
        left.horizontal_orientation == right.horizontal_orientation && same_view(left.language, right.language) &&
        left.kerning == right.kerning && left.alignment == right.alignment && left.decoration == right.decoration &&
        same_view(left.path, right.path) && same_map_bits(left.path_map, right.path_map) &&
        same_bits(left.start_offset, right.start_offset) && left.offset_fraction == right.offset_fraction &&
        same_bits(left.path_advance, right.path_advance);
    return result;
}

bool same_inherited(const InheritedStyle& left, const InheritedStyle& right) noexcept {
    if (!same_text(left.text, right.text)) return false;
    if (!same_bits(left.anchor, right.anchor) || !same_bits(left.text_align, right.text_align) ||
        !same_bits(left.display_align, right.display_align) || !same_bits(left.line_increment, right.line_increment) ||
        left.preserve != right.preserve || !same_bits(left.kerning, right.kerning)) {
        return false;
    }
    if (!same_paint(left.fill, right.fill) || !same_paint(left.stroke, right.stroke) ||
        !same_bits(left.fill_opacity, right.fill_opacity) || !same_bits(left.stroke_opacity, right.stroke_opacity) ||
        !same_length(left.stroke_width, right.stroke_width) || !same_bits(left.miter_limit, right.miter_limit) ||
        left.cap != right.cap || left.join != right.join || left.fill_rule != right.fill_rule ||
        left.clip_rule != right.clip_rule) {
        return false;
    }
    if (left.dash_count != right.dash_count || left.dash_overflow != right.dash_overflow ||
        !same_length(left.dash_offset, right.dash_offset) || !same_colour(left.color, right.color) ||
        left.visible != right.visible) {
        return false;
    }
    for (std::size_t index = 0U; index < left.dashes.size(); ++index) {
        if (!same_length(left.dashes[index], right.dashes[index])) return false;
    }
    return true;
}

bool same_own(const OwnStyle& left, const OwnStyle& right) noexcept {
    const bool result =
        same_bits(left.opacity, right.opacity) && left.displayed == right.displayed &&
        same_view(left.clip_path, right.clip_path) && same_view(left.mask, right.mask) &&
        left.filtered == right.filtered && left.non_scaling == right.non_scaling && left.blended == right.blended &&
        left.markers == right.markers && left.has_alignment == right.has_alignment &&
        left.alignment == right.alignment && left.unicode_bidi == right.unicode_bidi &&
        same_paint(left.stop_color, right.stop_color) && same_bits(left.stop_opacity, right.stop_opacity) &&
        same_paint(left.solid_color, right.solid_color) && same_bits(left.solid_opacity, right.solid_opacity);
    return result;
}

} // namespace

bool same_style(const Style& left, const Style& right) noexcept {
    const bool result = same_inherited(left.in, right.in) && same_own(left.own, right.own);
    return result;
}

Style inherit_from(const Style& parent) noexcept {
    Style style{};
    style.in = parent.in;
    return style;
}

bool is_presentation_attribute(const std::string_view name) noexcept {
    if (name.size() < 4 || name.size() > 32) { return false; }
    const std::size_t id = indexed[bucket(name)];
    return id != 0 && name == presentation_names[id - 1];
}

void apply_declaration(Style& style, const Style& parent, const std::string_view name, const std::string_view raw,
                       Diagnostics& diagnostics) noexcept {
    std::string_view value = trimmed(raw);
    const std::size_t important = value.find("!important");
    if (important != std::string_view::npos) value = trimmed(value.substr(0U, important));
    const bool inherit = value == "inherit";
    InheritedStyle& in = style.in;
    OwnStyle& own = style.own;
    bool valid = true;
    if (apply_text_declaration(style, parent, name, value, inherit, valid)) {
        // A text property (below).
    } else if (name == "fill" || name == "stroke") {
        PaintSpec& paint = name == "fill" ? in.fill : in.stroke;
        const PaintSpec& inherited = name == "fill" ? parent.in.fill : parent.in.stroke;
        const PaintParse parsed = parse_paint(value, paint);
        if (parsed == PaintParse::inherit) paint = inherited;
        valid = parsed != PaintParse::invalid;
    } else if (name == "fill-opacity") {
        valid = inherit ? (in.fill_opacity = parent.in.fill_opacity, true) : read_opacity(value, in.fill_opacity);
    } else if (name == "stroke-opacity") {
        valid = inherit ? (in.stroke_opacity = parent.in.stroke_opacity, true) : read_opacity(value, in.stroke_opacity);
    } else if (name == "fill-rule") {
        valid = inherit ? (in.fill_rule = parent.in.fill_rule, true) : read_rule(value, in.fill_rule);
    } else if (name == "clip-rule") {
        valid = inherit ? (in.clip_rule = parent.in.clip_rule, true) : read_rule(value, in.clip_rule);
    } else if (name == "stroke-width") {
        Length width{};
        valid = inherit || (parse_length(value, width) && width.value >= 0.0);
        in.stroke_width = inherit ? parent.in.stroke_width : (valid ? width : in.stroke_width);
    } else if (name == "stroke-miterlimit") {
        double limit = 0.0;
        float narrow = 0.0F;
        valid = inherit || (parse_number(value, limit) && limit >= 1.0 && narrowed(limit, narrow));
        in.miter_limit = inherit ? parent.in.miter_limit : (valid ? narrow : in.miter_limit);
    } else if (name == "stroke-linecap") {
        if (inherit) {
            in.cap = parent.in.cap;
        } else if (value == "butt") {
            in.cap = LineCap::butt;
        } else if (value == "round") {
            in.cap = LineCap::round;
        } else if (value == "square") {
            in.cap = LineCap::square;
        } else {
            valid = false;
        }
    } else if (name == "stroke-linejoin") {
        if (inherit) {
            in.join = parent.in.join;
        } else if (value == "miter" || value == "miter-clip" || value == "arcs") {
            in.join = LineJoin::miter;
        } else if (value == "round") {
            in.join = LineJoin::round;
        } else if (value == "bevel") {
            in.join = LineJoin::bevel;
        } else {
            valid = false;
        }
    } else if (name == "stroke-dasharray") {
        if (inherit) {
            in.dash_count = parent.in.dash_count;
            in.dash_overflow = parent.in.dash_overflow;
            in.dashes = parent.in.dashes;
        } else {
            valid = read_dashes(value, in);
        }
    } else if (name == "stroke-dashoffset") {
        Length offset{};
        valid = inherit || parse_length(value, offset);
        in.dash_offset = inherit ? parent.in.dash_offset : (valid ? offset : in.dash_offset);
    } else if (name == "color") {
        Colour colour{};
        if (inherit || value == "currentColor") {
            in.color = parent.in.color;
        } else if (parse_colour(value, colour)) {
            in.color = colour;
        } else {
            valid = false;
        }
    } else if (name == "visibility") {
        if (inherit) {
            in.visible = parent.in.visible;
        } else {
            in.visible = value == "visible";
            valid = in.visible || value == "hidden" || value == "collapse";
        }
    } else if (name == "opacity") {
        valid = inherit ? (own.opacity = parent.own.opacity, true) : read_opacity(value, own.opacity);
    } else if (name == "display") {
        own.displayed = inherit ? parent.own.displayed : value != "none";
    } else if (name == "clip-path") {
        std::string_view id{};
        if (inherit) {
            own.clip_path = parent.own.clip_path;
        } else if (value == "none") {
            own.clip_path = std::string_view();
        } else if (parse_url(value, id)) {
            own.clip_path = id;
        } else {
            valid = false;
        }
    } else if (name == "mask") {
        std::string_view id{};
        if (inherit) {
            own.mask = parent.own.mask;
        } else if (value == "none") {
            own.mask = std::string_view();
        } else if (parse_url(value, id)) {
            own.mask = id;
        } else {
            valid = false;
        }
    } else if (name == "filter") {
        own.filtered = inherit ? parent.own.filtered : value != "none";
    } else if (name == "vector-effect") {
        own.non_scaling = value == "non-scaling-stroke";
    } else if (name == "mix-blend-mode" || name == "isolation") {
        own.blended = value != "normal" && value != "auto";
    } else if (name == "marker" || name == "marker-start" || name == "marker-mid" || name == "marker-end") {
        own.markers = value != "none";
    } else if (name == "stop-color" || name == "solid-color") {
        PaintSpec& paint = name == "stop-color" ? own.stop_color : own.solid_color;
        PaintSpec parsed{};
        const PaintParse read = parse_paint(value, parsed);
        valid = read == PaintParse::parsed &&
                (parsed.kind == PaintSpecKind::colour || parsed.kind == PaintSpecKind::current_colour ||
                 parsed.kind == PaintSpecKind::variable);
        if (valid) paint = parsed;
        if (read == PaintParse::inherit) {
            paint = name == "stop-color" ? parent.own.stop_color : parent.own.solid_color;
            valid = true;
        }
    } else if (name == "stop-opacity") {
        valid = inherit ? (own.stop_opacity = parent.own.stop_opacity, true) : read_opacity(value, own.stop_opacity);
    } else if (name == "solid-opacity") {
        valid = inherit ? (own.solid_opacity = parent.own.solid_opacity, true) : read_opacity(value, own.solid_opacity);
    }
    if (!valid) count_skipped(diagnostics, Skipped::invalid_value);
}

void apply_declarations(Style& style, const Style& parent, const std::string_view block,
                        Diagnostics& diagnostics) noexcept {
    std::size_t at = 0U;
    while (at < block.size()) {
        std::size_t end = block.find(';', at);
        if (end == std::string_view::npos) end = block.size();
        const std::string_view declaration = block.substr(at, end - at);
        const std::size_t colon = declaration.find(':');
        if (colon != std::string_view::npos) {
            const std::string_view name = trimmed(declaration.substr(0U, colon));
            const std::string_view value = declaration.substr(colon + 1U);
            if (!name.empty()) apply_declaration(style, parent, name, value, diagnostics);
        }
        at = end + 1U;
    }
}

void read_rules(const std::string_view css, const std::span<Rule> rules, std::size_t& count,
                Diagnostics& diagnostics) noexcept {
    std::size_t at = 0U;
    while (true) {
        skip_css_space(css, at);
        if (at >= css.size()) break;
        if (css[at] == '@') {
            // At-rules (@media, @font-face, @import) are not followed.
            count_skipped(diagnostics, Skipped::unsupported_selector);
            // The rule ends at the first ';' or '{' met: one forward look,
            // never a search past it for the other character.
            const std::size_t end = css.find_first_of(";{", at);
            if (end == std::string_view::npos) {
                at = css.size();
            } else if (css[end] == '{') {
                at = block_end(css, end) + 1U;
            } else {
                at = end + 1U;
            }
            continue;
        }
        const std::size_t open = css.find('{', at);
        if (open == std::string_view::npos) break;
        const std::size_t close = block_end(css, open);
        const std::string_view selectors = css.substr(at, open - at);
        const std::string_view block = css.substr(open + 1U, close - open - 1U);
        at = close + 1U;
        std::size_t start = 0U;
        while (start <= selectors.size()) {
            std::size_t comma = selectors.find(',', start);
            if (comma == std::string_view::npos) comma = selectors.size();
            Rule rule{};
            if (read_selector(selectors.substr(start, comma - start), rule)) {
                rule.block = block;
                rule.order = static_cast<std::uint32_t>(count);
                if (count < rules.size()) rules[count] = rule;
                ++count;
            } else {
                count_skipped(diagnostics, Skipped::unsupported_selector);
            }
            start = comma + 1U;
        }
    }
}

void sort_rules(const std::span<Rule> rules) noexcept {
    std::sort(rules.begin(), rules.end(), RuleOrder{});
}

std::size_t match_rules(const std::span<const Rule> rules, const std::string_view type, const std::string_view id,
                        const std::string_view classes, std::array<std::uint32_t, maximum_matches>& matches,
                        Diagnostics& diagnostics) noexcept {
    std::size_t count = 0U;
    bool dropped = false;
    if (rules.empty()) return 0U;
    if (!id.empty()) add_matches(rules, RuleBucket::id, id, type, id, classes, matches, count, dropped);
    std::size_t at = 0U;
    while (at < classes.size()) {
        while (at < classes.size() && is_space(classes[at])) ++at;
        std::size_t end = at;
        while (end < classes.size() && !is_space(classes[end])) ++end;
        if (end > at) {
            add_matches(rules, RuleBucket::class_name, classes.substr(at, end - at), type, id, classes, matches, count,
                        dropped);
        }
        at = end;
    }
    add_matches(rules, RuleBucket::type, type, type, id, classes, matches, count, dropped);
    add_matches(rules, RuleBucket::universal, std::string_view(), type, id, classes, matches, count, dropped);
    if (dropped) count_skipped(diagnostics, Skipped::unsupported_selector);
    // Cascade order: specificity, then document order (insertion sort; at
    // most maximum_matches).
    for (std::size_t index = 1U; index < count; ++index) {
        const std::uint32_t moving = matches[index];
        std::size_t place = index;
        while (place > 0U) {
            const Rule& before = rules[matches[place - 1U]];
            const Rule& current = rules[moving];
            const bool later = before.specificity > current.specificity ||
                               (before.specificity == current.specificity && before.order > current.order);
            if (!later) break;
            matches[place] = matches[place - 1U];
            --place;
        }
        matches[place] = moving;
    }
    return count;
}

} // namespace stx_svg::detail
