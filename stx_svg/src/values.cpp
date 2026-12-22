// The reader's value grammar (values.hpp).

#include "values.hpp"

#include "stxlib/math.hpp"
#include "stxlib/numeric_text.hpp"
#include "stxlib/text_view.hpp"

#include <array>
#include <cmath>

namespace stx_svg::detail {

namespace {

constexpr double pi = 3.14159265358979323846;

struct NamedColour final {
    std::string_view name;
    std::uint32_t rgb;
};

// The CSS colour keywords (CSS Color 4, section 6.1), sorted for a binary
// search.
constexpr std::array<NamedColour, 148> named_colours{{
    {"aliceblue", 0xF0F8FFU},       {"antiquewhite", 0xFAEBD7U},     {"aqua", 0x00FFFFU},
    {"aquamarine", 0x7FFFD4U},      {"azure", 0xF0FFFFU},            {"beige", 0xF5F5DCU},
    {"bisque", 0xFFE4C4U},          {"black", 0x000000U},            {"blanchedalmond", 0xFFEBCDU},
    {"blue", 0x0000FFU},            {"blueviolet", 0x8A2BE2U},       {"brown", 0xA52A2AU},
    {"burlywood", 0xDEB887U},       {"cadetblue", 0x5F9EA0U},        {"chartreuse", 0x7FFF00U},
    {"chocolate", 0xD2691EU},       {"coral", 0xFF7F50U},            {"cornflowerblue", 0x6495EDU},
    {"cornsilk", 0xFFF8DCU},        {"crimson", 0xDC143CU},          {"cyan", 0x00FFFFU},
    {"darkblue", 0x00008BU},        {"darkcyan", 0x008B8BU},         {"darkgoldenrod", 0xB8860BU},
    {"darkgray", 0xA9A9A9U},        {"darkgreen", 0x006400U},        {"darkgrey", 0xA9A9A9U},
    {"darkkhaki", 0xBDB76BU},       {"darkmagenta", 0x8B008BU},      {"darkolivegreen", 0x556B2FU},
    {"darkorange", 0xFF8C00U},      {"darkorchid", 0x9932CCU},       {"darkred", 0x8B0000U},
    {"darksalmon", 0xE9967AU},      {"darkseagreen", 0x8FBC8FU},     {"darkslateblue", 0x483D8BU},
    {"darkslategray", 0x2F4F4FU},   {"darkslategrey", 0x2F4F4FU},    {"darkturquoise", 0x00CED1U},
    {"darkviolet", 0x9400D3U},      {"deeppink", 0xFF1493U},         {"deepskyblue", 0x00BFFFU},
    {"dimgray", 0x696969U},         {"dimgrey", 0x696969U},          {"dodgerblue", 0x1E90FFU},
    {"firebrick", 0xB22222U},       {"floralwhite", 0xFFFAF0U},      {"forestgreen", 0x228B22U},
    {"fuchsia", 0xFF00FFU},         {"gainsboro", 0xDCDCDCU},        {"ghostwhite", 0xF8F8FFU},
    {"gold", 0xFFD700U},            {"goldenrod", 0xDAA520U},        {"gray", 0x808080U},
    {"green", 0x008000U},           {"greenyellow", 0xADFF2FU},      {"grey", 0x808080U},
    {"honeydew", 0xF0FFF0U},        {"hotpink", 0xFF69B4U},          {"indianred", 0xCD5C5CU},
    {"indigo", 0x4B0082U},          {"ivory", 0xFFFFF0U},            {"khaki", 0xF0E68CU},
    {"lavender", 0xE6E6FAU},        {"lavenderblush", 0xFFF0F5U},    {"lawngreen", 0x7CFC00U},
    {"lemonchiffon", 0xFFFACDU},    {"lightblue", 0xADD8E6U},        {"lightcoral", 0xF08080U},
    {"lightcyan", 0xE0FFFFU},       {"lightgoldenrodyellow", 0xFAFAD2U}, {"lightgray", 0xD3D3D3U},
    {"lightgreen", 0x90EE90U},      {"lightgrey", 0xD3D3D3U},        {"lightpink", 0xFFB6C1U},
    {"lightsalmon", 0xFFA07AU},     {"lightseagreen", 0x20B2AAU},    {"lightskyblue", 0x87CEFAU},
    {"lightslategray", 0x778899U},  {"lightslategrey", 0x778899U},   {"lightsteelblue", 0xB0C4DEU},
    {"lightyellow", 0xFFFFE0U},     {"lime", 0x00FF00U},             {"limegreen", 0x32CD32U},
    {"linen", 0xFAF0E6U},           {"magenta", 0xFF00FFU},          {"maroon", 0x800000U},
    {"mediumaquamarine", 0x66CDAAU}, {"mediumblue", 0x0000CDU},      {"mediumorchid", 0xBA55D3U},
    {"mediumpurple", 0x9370DBU},    {"mediumseagreen", 0x3CB371U},   {"mediumslateblue", 0x7B68EEU},
    {"mediumspringgreen", 0x00FA9AU}, {"mediumturquoise", 0x48D1CCU}, {"mediumvioletred", 0xC71585U},
    {"midnightblue", 0x191970U},    {"mintcream", 0xF5FFFAU},        {"mistyrose", 0xFFE4E1U},
    {"moccasin", 0xFFE4B5U},        {"navajowhite", 0xFFDEADU},      {"navy", 0x000080U},
    {"oldlace", 0xFDF5E6U},         {"olive", 0x808000U},            {"olivedrab", 0x6B8E23U},
    {"orange", 0xFFA500U},          {"orangered", 0xFF4500U},        {"orchid", 0xDA70D6U},
    {"palegoldenrod", 0xEEE8AAU},   {"palegreen", 0x98FB98U},        {"paleturquoise", 0xAFEEEEU},
    {"palevioletred", 0xDB7093U},   {"papayawhip", 0xFFEFD5U},       {"peachpuff", 0xFFDAB9U},
    {"peru", 0xCD853FU},            {"pink", 0xFFC0CBU},             {"plum", 0xDDA0DDU},
    {"powderblue", 0xB0E0E6U},      {"purple", 0x800080U},           {"rebeccapurple", 0x663399U},
    {"red", 0xFF0000U},             {"rosybrown", 0xBC8F8FU},        {"royalblue", 0x4169E1U},
    {"saddlebrown", 0x8B4513U},     {"salmon", 0xFA8072U},           {"sandybrown", 0xF4A460U},
    {"seagreen", 0x2E8B57U},        {"seashell", 0xFFF5EEU},         {"sienna", 0xA0522DU},
    {"silver", 0xC0C0C0U},          {"skyblue", 0x87CEEBU},          {"slateblue", 0x6A5ACDU},
    {"slategray", 0x708090U},       {"slategrey", 0x708090U},        {"snow", 0xFFFAFAU},
    {"springgreen", 0x00FF7FU},     {"steelblue", 0x4682B4U},        {"tan", 0xD2B48CU},
    {"teal", 0x008080U},            {"thistle", 0xD8BFD8U},          {"tomato", 0xFF6347U},
    {"turquoise", 0x40E0D0U},       {"violet", 0xEE82EEU},           {"wheat", 0xF5DEB3U},
    {"white", 0xFFFFFFU},           {"whitesmoke", 0xF5F5F5U},       {"yellow", 0xFFFF00U},
    {"yellowgreen", 0x9ACD32U},
}};

char lower(const char character) noexcept {
    const char result = character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character;
    return result;
}

bool is_digit(const char character) noexcept {
    const bool result = character >= '0' && character <= '9';
    return result;
}

int hex_value(const char character) noexcept {
    int value = -1;
    if (character >= '0' && character <= '9') value = character - '0';
    if (character >= 'a' && character <= 'f') value = character - 'a' + 10;
    if (character >= 'A' && character <= 'F') value = character - 'A' + 10;
    return value;
}

void skip_spaces(const std::string_view text, std::size_t& at) noexcept {
    while (at < text.size() && is_space(text[at])) ++at;
}

// White space with at most one comma.
void skip_separator(const std::string_view text, std::size_t& at) noexcept {
    skip_spaces(text, at);
    if (at < text.size() && text[at] == ',') {
        ++at;
        skip_spaces(text, at);
    }
}

std::uint8_t byte_of(const double value) noexcept {
    double clamped = value;
    if (!(clamped > 0.0)) clamped = 0.0;
    if (clamped > 255.0) clamped = 255.0;
    const std::uint8_t result = static_cast<std::uint8_t>(clamped + 0.5);
    return result;
}

Colour colour_of(const std::uint32_t rgb) noexcept {
    const Colour colour{static_cast<std::uint8_t>((rgb >> 16U) & 0xFFU), static_cast<std::uint8_t>((rgb >> 8U) & 0xFFU),
                        static_cast<std::uint8_t>(rgb & 0xFFU), 255U};
    return colour;
}

bool named_colour(const std::string_view text, Colour& colour) noexcept {
    std::array<char, 24> folded{};
    if (text.size() > folded.size()) return false;
    for (std::size_t index = 0U; index < text.size(); ++index) folded[index] = lower(text[index]);
    const std::string_view key(folded.data(), text.size());
    if (key == "transparent") {
        colour = Colour{0U, 0U, 0U, 0U};
        return true;
    }
    std::size_t low = 0U;
    std::size_t high = named_colours.size();
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2U;
        const int order = named_colours[middle].name.compare(key);
        if (order == 0) {
            colour = colour_of(named_colours[middle].rgb);
            return true;
        }
        if (order < 0) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return false;
}

bool hex_colour(const std::string_view digits, Colour& colour) noexcept {
    std::array<int, 8> values{};
    if (digits.size() != 3U && digits.size() != 4U && digits.size() != 6U && digits.size() != 8U) return false;
    for (std::size_t index = 0U; index < digits.size(); ++index) {
        values[index] = hex_value(digits[index]);
        if (values[index] < 0) return false;
    }
    if (digits.size() <= 4U) {
        colour.red = static_cast<std::uint8_t>(values[0] * 17);
        colour.green = static_cast<std::uint8_t>(values[1] * 17);
        colour.blue = static_cast<std::uint8_t>(values[2] * 17);
        colour.alpha = digits.size() == 4U ? static_cast<std::uint8_t>(values[3] * 17) : 255U;
        return true;
    }
    colour.red = static_cast<std::uint8_t>(values[0] * 16 + values[1]);
    colour.green = static_cast<std::uint8_t>(values[2] * 16 + values[3]);
    colour.blue = static_cast<std::uint8_t>(values[4] * 16 + values[5]);
    colour.alpha = digits.size() == 8U ? static_cast<std::uint8_t>(values[6] * 16 + values[7]) : 255U;
    return true;
}

// One argument of a functional colour: a number, a percentage, or (for a
// hue) an angle in deg, rad, grad or turn. `percent` tells which it was.
bool colour_argument(const std::string_view text, std::size_t& at, double& value, bool& percent) noexcept {
    if (!read_number(text, at, value)) return false;
    percent = false;
    if (at < text.size() && text[at] == '%') {
        percent = true;
        ++at;
        return true;
    }
    const std::string_view rest = text.substr(at);
    if (starts_folded(rest, "deg")) {
        at += 3U;
    } else if (starts_folded(rest, "grad")) {
        value = value * 0.9;
        at += 4U;
    } else if (starts_folded(rest, "rad")) {
        value = value * 180.0 / pi;
        at += 3U;
    } else if (starts_folded(rest, "turn")) {
        value = value * 360.0;
        at += 4U;
    }
    return true;
}

double hue_channel(const double m1, const double m2, double hue) noexcept {
    if (hue < 0.0) hue += 1.0;
    if (hue > 1.0) hue -= 1.0;
    double result = m1;
    if (hue * 6.0 < 1.0) {
        result = m1 + (m2 - m1) * hue * 6.0;
    } else if (hue * 2.0 < 1.0) {
        result = m2;
    } else if (hue * 3.0 < 2.0) {
        result = m1 + (m2 - m1) * (2.0 / 3.0 - hue) * 6.0;
    }
    return result;
}

// rgb(), rgba(), hsl(), hsla(): `body` is the text inside the parentheses.
bool functional_colour(const std::string_view body, const bool hsl, Colour& colour) noexcept {
    std::array<double, 4> values{0.0, 0.0, 0.0, 1.0};
    std::array<bool, 4> percents{};
    std::size_t at = 0U;
    std::size_t count = 0U;
    while (count < 4U) {
        skip_spaces(body, at);
        if (at >= body.size()) break;
        if (count == 3U || (count > 0U && body[at] == '/')) {
            if (body[at] == '/') {
                ++at;
                count = 3U;
            }
        }
        if (!colour_argument(body, at, values[count], percents[count])) return false;
        ++count;
        skip_spaces(body, at);
        if (at < body.size() && body[at] == ',') ++at;
    }
    skip_spaces(body, at);
    if (at != body.size() || count < 3U) return false;
    double alpha = percents[3] ? values[3] / 100.0 : values[3];
    if (alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    colour.alpha = byte_of(alpha * 255.0);
    if (!hsl) {
        colour.red = byte_of(percents[0] ? values[0] * 2.55 : values[0]);
        colour.green = byte_of(percents[1] ? values[1] * 2.55 : values[1]);
        colour.blue = byte_of(percents[2] ? values[2] * 2.55 : values[2]);
        return true;
    }
    double hue = std::fmod(values[0], 360.0);
    if (hue < 0.0) hue += 360.0;
    hue = hue / 360.0;
    double saturation = values[1] / 100.0;
    double lightness = values[2] / 100.0;
    saturation = saturation < 0.0 ? 0.0 : (saturation > 1.0 ? 1.0 : saturation);
    lightness = lightness < 0.0 ? 0.0 : (lightness > 1.0 ? 1.0 : lightness);
    const double m2 = lightness <= 0.5 ? lightness * (saturation + 1.0) : lightness + saturation - lightness * saturation;
    const double m1 = lightness * 2.0 - m2;
    colour.red = byte_of(hue_channel(m1, m2, hue + 1.0 / 3.0) * 255.0);
    colour.green = byte_of(hue_channel(m1, m2, hue) * 255.0);
    colour.blue = byte_of(hue_channel(m1, m2, hue - 1.0 / 3.0) * 255.0);
    return true;
}

// The text inside "name(" ... ")" when `text` is that call; the call's end
// is the matching parenthesis (calls do not nest in colours).
bool call_body(const std::string_view text, const std::string_view name, std::string_view& body,
               std::string_view& rest) noexcept {
    if (!starts_folded(text, name)) return false;
    std::size_t at = name.size();
    skip_spaces(text, at);
    if (at >= text.size() || text[at] != '(') return false;
    const std::size_t open = at + 1U;
    int depth = 1;
    std::size_t close = open;
    while (close < text.size()) {
        if (text[close] == '(') ++depth;
        if (text[close] == ')') {
            --depth;
            if (depth == 0) break;
        }
        ++close;
    }
    if (close >= text.size()) return false;
    body = text.substr(open, close - open);
    rest = trimmed(text.substr(close + 1U));
    return true;
}

// A fallback after url() or inside var(): none, currentColor or a colour.
bool parse_fallback(const std::string_view text, PaintSpec& paint) noexcept {
    const std::string_view value = trimmed(text);
    paint.fallback_kind = PaintSpecKind::none;
    if (value.empty() || equal_folded(value, "none")) return true;
    if (equal_folded(value, "currentcolor")) {
        paint.fallback_kind = PaintSpecKind::current_colour;
        return true;
    }
    if (!parse_colour(value, paint.fallback)) return false;
    paint.fallback_kind = PaintSpecKind::colour;
    return true;
}

void multiply_into(Map& map, const Map& next) noexcept {
    map = multiply(map, next);
}

} // namespace

bool is_space(const char character) noexcept {
    const bool result = character == ' ' || character == '\t' || character == '\n' || character == '\r' ||
                        character == '\f';
    return result;
}

std::string_view trimmed(const std::string_view text) noexcept {
    std::size_t first = 0U;
    std::size_t last = text.size();
    while (first < last && is_space(text[first])) ++first;
    while (last > first && is_space(text[last - 1U])) --last;
    const std::string_view result = text.substr(first, last - first);
    return result;
}

bool equal_folded(const std::string_view text, const std::string_view lower_text) noexcept {
    if (text.size() != lower_text.size()) return false;
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if (lower(text[index]) != lower_text[index]) return false;
    }
    return true;
}

bool starts_folded(const std::string_view text, const std::string_view lower_text) noexcept {
    if (text.size() < lower_text.size()) return false;
    const bool result = equal_folded(text.substr(0U, lower_text.size()), lower_text);
    return result;
}

bool read_number(const std::string_view text, std::size_t& at, double& value) noexcept {
    std::size_t cursor = at;
    skip_separator(text, cursor);
    const std::size_t start = cursor;
    if (cursor < text.size() && (text[cursor] == '-' || text[cursor] == '+')) ++cursor;
    bool digits = false;
    while (cursor < text.size() && is_digit(text[cursor])) {
        digits = true;
        ++cursor;
    }
    if (cursor < text.size() && text[cursor] == '.') {
        ++cursor;
        while (cursor < text.size() && is_digit(text[cursor])) {
            digits = true;
            ++cursor;
        }
    }
    if (!digits) return false;
    if (cursor < text.size() && (text[cursor] == 'e' || text[cursor] == 'E')) {
        std::size_t exponent = cursor + 1U;
        if (exponent < text.size() && (text[exponent] == '-' || text[exponent] == '+')) ++exponent;
        bool exponent_digits = false;
        while (exponent < text.size() && is_digit(text[exponent])) {
            exponent_digits = true;
            ++exponent;
        }
        // "1em" is a number and a unit, not a broken exponent.
        if (exponent_digits) cursor = exponent;
    }
    // ASCII sign, digits, point and exponent: well-formed UTF-8.
    const stxlib::TextView number = stxlib::detail::TextViewAccess::adopt_validated(text.data() + start, cursor - start);
    const stxlib::text::Parsed<double> parsed = stxlib::text::parse_double(number);
    const double* const read = parsed.value();
    if (read == nullptr || !std::isfinite(*read)) return false;
    value = *read;
    at = cursor;
    return true;
}

bool parse_number(const std::string_view text, double& value) noexcept {
    std::size_t at = 0U;
    const std::string_view body = trimmed(text);
    if (!read_number(body, at, value)) return false;
    const bool whole = at == body.size();
    return whole;
}

bool parse_fraction(const std::string_view text, double& value) noexcept {
    std::size_t at = 0U;
    const std::string_view body = trimmed(text);
    if (!read_number(body, at, value)) return false;
    if (at < body.size() && body[at] == '%') {
        value = value / 100.0;
        ++at;
    }
    const bool whole = at == body.size();
    return whole;
}

bool parse_number_list(const std::string_view text, const std::span<double> values, std::size_t& count) noexcept {
    std::size_t at = 0U;
    count = 0U;
    while (true) {
        double value = 0.0;
        if (!read_number(text, at, value)) break;
        if (count < values.size()) values[count] = value;
        ++count;
    }
    skip_spaces(text, at);
    const bool whole = at == text.size();
    return whole;
}

bool parse_length(const std::string_view text, Length& length) noexcept {
    const std::string_view body = trimmed(text);
    std::size_t at = 0U;
    double value = 0.0;
    if (!read_number(body, at, value)) return false;
    const std::string_view unit = body.substr(at);
    Unit kind = Unit::number;
    if (unit.empty()) {
        kind = Unit::number;
    } else if (unit == "%") {
        kind = Unit::percent;
    } else if (equal_folded(unit, "px")) {
        kind = Unit::px;
    } else if (equal_folded(unit, "pt")) {
        kind = Unit::pt;
    } else if (equal_folded(unit, "pc")) {
        kind = Unit::pc;
    } else if (equal_folded(unit, "mm")) {
        kind = Unit::mm;
    } else if (equal_folded(unit, "cm")) {
        kind = Unit::cm;
    } else if (equal_folded(unit, "in")) {
        kind = Unit::in;
    } else if (equal_folded(unit, "em")) {
        kind = Unit::em;
    } else if (equal_folded(unit, "ex")) {
        kind = Unit::ex;
    } else {
        return false;
    }
    length.value = value;
    length.unit = kind;
    return true;
}

double resolve_length(const Length& length, const float viewport_width, const float viewport_height, const Axis axis,
                      bool& font_relative) noexcept {
    double result = length.value;
    switch (length.unit) {
    case Unit::number:
    case Unit::px: break;
    case Unit::pt: result = length.value * 96.0 / 72.0; break;
    case Unit::pc: result = length.value * 16.0; break;
    case Unit::mm: result = length.value * 96.0 / 25.4; break;
    case Unit::cm: result = length.value * 96.0 / 2.54; break;
    case Unit::in: result = length.value * 96.0; break;
    case Unit::em:
        font_relative = true;
        result = length.value * 16.0;
        break;
    case Unit::ex:
        font_relative = true;
        result = length.value * 8.0;
        break;
    case Unit::percent: {
        const double width = viewport_width;
        const double height = viewport_height;
        double base = width;
        if (axis == Axis::y) base = height;
        if (axis == Axis::diagonal) base = std::sqrt((width * width + height * height) / 2.0);
        result = length.value * base / 100.0;
        break;
    }
    default: break;
    }
    return result;
}

bool parse_colour(const std::string_view text, Colour& colour) noexcept {
    std::string_view value = trimmed(text);
    // An ICC colour after the sRGB fallback ("#cd853f icc-color(...)") is
    // ignored, as SVG 1.1 allows.
    const std::size_t icc = value.find("icc-color");
    if (icc != std::string_view::npos && icc > 0U) value = trimmed(value.substr(0U, icc));
    if (value.empty()) return false;
    if (value[0] == '#') {
        const bool parsed = hex_colour(value.substr(1U), colour);
        return parsed;
    }
    std::string_view body{};
    std::string_view rest{};
    if (call_body(value, "rgba", body, rest) || call_body(value, "rgb", body, rest)) {
        const bool parsed = rest.empty() && functional_colour(body, false, colour);
        return parsed;
    }
    if (call_body(value, "hsla", body, rest) || call_body(value, "hsl", body, rest)) {
        const bool parsed = rest.empty() && functional_colour(body, true, colour);
        return parsed;
    }
    const bool named = named_colour(value, colour);
    return named;
}

PaintParse parse_paint(const std::string_view text, PaintSpec& paint) noexcept {
    const std::string_view value = trimmed(text);
    PaintSpec result{};
    if (equal_folded(value, "inherit")) return PaintParse::inherit;
    if (equal_folded(value, "none")) {
        paint = result;
        return PaintParse::parsed;
    }
    if (equal_folded(value, "currentcolor")) {
        result.kind = PaintSpecKind::current_colour;
        paint = result;
        return PaintParse::parsed;
    }
    std::string_view body{};
    std::string_view rest{};
    if (call_body(value, "url", body, rest)) {
        std::string_view id{};
        if (!parse_url(value.substr(0U, value.size() - rest.size()), id)) return PaintParse::invalid;
        result.kind = PaintSpecKind::url;
        result.reference = id;
        if (!parse_fallback(rest, result)) return PaintParse::invalid;
        paint = result;
        return PaintParse::parsed;
    }
    if (call_body(value, "var", body, rest)) {
        if (!rest.empty()) return PaintParse::invalid;
        const std::size_t comma = body.find(',');
        const std::string_view name = trimmed(body.substr(0U, comma));
        if (name.size() < 3U || name[0] != '-' || name[1] != '-') return PaintParse::invalid;
        result.kind = PaintSpecKind::variable;
        result.reference = name.substr(2U);
        if (comma != std::string_view::npos && !parse_fallback(body.substr(comma + 1U), result)) {
            return PaintParse::invalid;
        }
        paint = result;
        return PaintParse::parsed;
    }
    if (!parse_colour(value, result.colour)) return PaintParse::invalid;
    result.kind = PaintSpecKind::colour;
    paint = result;
    return PaintParse::parsed;
}

bool parse_transform(const std::string_view text, Map& map) noexcept {
    map = Map{};
    std::size_t at = 0U;
    Map result{};
    while (true) {
        skip_separator(text, at);
        if (at >= text.size()) break;
        std::size_t name_end = at;
        while (name_end < text.size() && ((text[name_end] >= 'a' && text[name_end] <= 'z') ||
                                          (text[name_end] >= 'A' && text[name_end] <= 'Z'))) {
            ++name_end;
        }
        const std::string_view name = text.substr(at, name_end - at);
        at = name_end;
        skip_spaces(text, at);
        if (at >= text.size() || text[at] != '(') return false;
        ++at;
        std::array<double, 6> arguments{};
        std::size_t count = 0U;
        while (count < arguments.size()) {
            double value = 0.0;
            if (!read_number(text, at, value)) break;
            arguments[count] = value;
            ++count;
        }
        skip_spaces(text, at);
        if (at >= text.size() || text[at] != ')') return false;
        ++at;
        // Every argument, and every value made from one, as a float.
        std::array<float, 6> narrow{};
        for (std::size_t index = 0U; index < count; ++index) {
            if (!narrowed(arguments[index], narrow[index])) return false;
        }
        Map next{};
        if (name == "matrix" && count == 6U) {
            next = Map{narrow[0], narrow[1], narrow[2], narrow[3], narrow[4], narrow[5]};
        } else if (name == "translate" && (count == 1U || count == 2U)) {
            next.e = narrow[0];
            next.f = count == 2U ? narrow[1] : 0.0F;
        } else if (name == "scale" && (count == 1U || count == 2U)) {
            next.a = narrow[0];
            next.d = count == 2U ? narrow[1] : next.a;
        } else if (name == "rotate" && (count == 1U || count == 3U)) {
            double sine = 0.0;
            double cosine = 1.0;
            stxlib::math::sincos(arguments[0] * pi / 180.0, sine, cosine);
            const Map rotation{static_cast<float>(cosine), static_cast<float>(sine), static_cast<float>(-sine),
                               static_cast<float>(cosine), 0.0F, 0.0F};
            if (count == 3U) {
                const float cx = narrow[1];
                const float cy = narrow[2];
                const Map there{1.0F, 0.0F, 0.0F, 1.0F, cx, cy};
                const Map back{1.0F, 0.0F, 0.0F, 1.0F, -cx, -cy};
                next = multiply(multiply(there, rotation), back);
            } else {
                next = rotation;
            }
        } else if (name == "skewX" && count == 1U) {
            if (!narrowed(stxlib::math::tan(arguments[0] * pi / 180.0), next.c)) return false;
        } else if (name == "skewY" && count == 1U) {
            if (!narrowed(stxlib::math::tan(arguments[0] * pi / 180.0), next.b)) return false;
        } else {
            return false;
        }
        multiply_into(result, next);
    }
    const bool finite = std::isfinite(result.a) && std::isfinite(result.b) && std::isfinite(result.c) &&
                        std::isfinite(result.d) && std::isfinite(result.e) && std::isfinite(result.f);
    if (!finite) return false;
    map = result;
    return true;
}

bool parse_view_box(const std::string_view text, Box& box) noexcept {
    std::array<double, 4> values{};
    std::size_t count = 0U;
    if (!parse_number_list(text, values, count) || count != 4U) return false;
    if (!(values[2] > 0.0) || !(values[3] > 0.0)) return false;
    Box read{};
    if (!narrowed(values[0], read.left) || !narrowed(values[1], read.top) || !narrowed(values[0] + values[2], read.right) ||
        !narrowed(values[1] + values[3], read.bottom)) {
        return false;
    }
    box = read;
    return true;
}

bool parse_aspect(const std::string_view text, Align& align, bool& slice) noexcept {
    std::string_view value = trimmed(text);
    if (starts_folded(value, "defer")) value = trimmed(value.substr(5U));
    const std::size_t space = value.find_first_of(" \t\r\n");
    const std::string_view name = value.substr(0U, space);
    const std::string_view mode = space == std::string_view::npos ? std::string_view() : trimmed(value.substr(space));
    constexpr std::array<std::string_view, 10> names{"none",     "xMinYMin", "xMidYMin", "xMaxYMin", "xMinYMid",
                                                     "xMidYMid", "xMaxYMid", "xMinYMax", "xMidYMax", "xMaxYMax"};
    std::size_t found = names.size();
    for (std::size_t index = 0U; index < names.size(); ++index) {
        if (name == names[index]) found = index;
    }
    if (found == names.size()) return false;
    if (!mode.empty() && mode != "meet" && mode != "slice") return false;
    align = static_cast<Align>(found);
    slice = mode == "slice";
    return true;
}

bool parse_url(const std::string_view text, std::string_view& id) noexcept {
    const std::string_view value = trimmed(text);
    std::string_view body{};
    std::string_view rest{};
    if (!call_body(value, "url", body, rest) || !rest.empty()) return false;
    std::string_view inner = trimmed(body);
    if (inner.size() >= 2U && (inner[0] == '\'' || inner[0] == '"') && inner[inner.size() - 1U] == inner[0]) {
        inner = trimmed(inner.substr(1U, inner.size() - 2U));
    }
    const bool parsed = parse_href(inner, id);
    return parsed;
}

bool parse_href(const std::string_view text, std::string_view& id) noexcept {
    const std::string_view value = trimmed(text);
    // Only references into the same document are followed.
    if (value.size() < 2U || value[0] != '#') return false;
    id = value.substr(1U);
    return true;
}

Map viewport_map(const Box& view_box, const Align align, const bool slice, const float x, const float y,
                 const float width, const float height) noexcept {
    Frame frame{};
    frame.has_view_box = 1U;
    frame.view_box = view_box;
    frame.align = align;
    frame.slice = slice ? 1U : 0U;
    Map map = frame_map(frame, width, height);
    map.e += x;
    map.f += y;
    return map;
}

float map_scale(const Map& map) noexcept {
    const float determinant = map.a * map.d - map.b * map.c;
    const float scale = std::sqrt(std::fabs(determinant));
    return scale;
}

bool same_map(const Map& left, const Map& right) noexcept {
    const bool same = left.a == right.a && left.b == right.b && left.c == right.c && left.d == right.d &&
                      left.e == right.e && left.f == right.f;
    return same;
}

} // namespace stx_svg::detail
