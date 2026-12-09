// The writer (writer.hpp).

#include "stx_json/writer.hpp"

#include <charconv>
#include <cmath>
#include <new>
#include <stdexcept>
#include <system_error>

namespace stx_json {

namespace {

using detail::Node;
using detail::NodeKind;

// The length of the well-formed UTF-8 sequence at `at`, or 0 (the reader's
// rules: no overlong form, no surrogate, nothing above U+10FFFF).
[[nodiscard]] std::size_t sequence_length(const std::string_view text, const std::size_t at) noexcept {
    const unsigned char lead = static_cast<unsigned char>(text[at]);
    if (lead < 0x80U) return 1U;
    std::size_t length = 0U;
    unsigned char second_low = 0x80U;
    unsigned char second_high = 0xBFU;
    if (lead >= 0xC2U && lead <= 0xDFU) {
        length = 2U;
    } else if (lead == 0xE0U) {
        length = 3U;
        second_low = 0xA0U;
    } else if ((lead >= 0xE1U && lead <= 0xECU) || lead == 0xEEU || lead == 0xEFU) {
        length = 3U;
    } else if (lead == 0xEDU) {
        length = 3U;
        second_high = 0x9FU;
    } else if (lead == 0xF0U) {
        length = 4U;
        second_low = 0x90U;
    } else if (lead >= 0xF1U && lead <= 0xF3U) {
        length = 4U;
    } else if (lead == 0xF4U) {
        length = 4U;
        second_high = 0x8FU;
    } else {
        return 0U;
    }
    if (text.size() - at < length) return 0U;
    const unsigned char second = static_cast<unsigned char>(text[at + 1U]);
    if (second < second_low || second > second_high) return 0U;
    for (std::size_t index = 2U; index < length; ++index) {
        if ((static_cast<unsigned char>(text[at + index]) & 0xC0U) != 0x80U) return 0U;
    }
    return length;
}

[[nodiscard]] bool number_grammar(const std::string_view text) noexcept {
    std::size_t at = 0U;
    if (at < text.size() && text[at] == '-') at += 1U;
    if (at == text.size()) return false;
    if (text[at] == '0') {
        at += 1U;
    } else if (text[at] >= '1' && text[at] <= '9') {
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') at += 1U;
    } else {
        return false;
    }
    if (at < text.size() && text[at] == '.') {
        at += 1U;
        if (at == text.size() || text[at] < '0' || text[at] > '9') return false;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') at += 1U;
    }
    if (at < text.size() && (text[at] == 'e' || text[at] == 'E')) {
        at += 1U;
        if (at < text.size() && (text[at] == '+' || text[at] == '-')) at += 1U;
        if (at == text.size() || text[at] < '0' || text[at] > '9') return false;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') at += 1U;
    }
    const bool whole = at == text.size();
    return whole;
}

constexpr char hex_digits[] = "0123456789abcdef";

} // namespace

std::string_view write_error_name(const WriteError error) noexcept {
    switch (error) {
    case WriteError::none:
        return "none";
    case WriteError::misuse:
        return "misuse";
    case WriteError::depth_exceeded:
        return "depth_exceeded";
    case WriteError::output_too_large:
        return "output_too_large";
    case WriteError::invalid_utf8:
        return "invalid_utf8";
    case WriteError::invalid_number:
        return "invalid_number";
    case WriteError::out_of_memory:
        return "out_of_memory";
    default:
        return "unknown";
    }
}

Writer::Writer(std::string& output, const std::size_t byte_limit) noexcept
    : output_(output), byte_limit_(byte_limit) {}

void Writer::fail(const WriteError error) noexcept {
    if (failure_ == WriteError::none) failure_ = error;
}

void Writer::append(const std::string_view text) noexcept {
    if (failure_ != WriteError::none) return;
    if (text.size() > byte_limit_ || output_.size() > byte_limit_ - text.size()) {
        fail(WriteError::output_too_large);
        return;
    }
    // The string's growth is the one place this writer allocates: a refused
    // allocation becomes the writer's named failure here, its edge.
    try {
        output_.append(text);
    } catch (const std::bad_alloc&) {
        fail(WriteError::out_of_memory);
    } catch (const std::length_error&) {
        fail(WriteError::out_of_memory);
    }
}

bool Writer::before_value() noexcept {
    if (failure_ != WriteError::none) return false;
    if (depth_ == 0U) {
        if (top_written_) {
            fail(WriteError::misuse);
            return false;
        }
        return true;
    }
    const Frame frame = frames_[depth_ - 1U];
    if (frame == Frame::object_awaiting_key) {
        fail(WriteError::misuse);
        return false;
    }
    if (frame == Frame::array && frame_has_value_[depth_ - 1U]) append(",");
    return failure_ == WriteError::none;
}

void Writer::after_value() noexcept {
    if (depth_ == 0U) {
        top_written_ = true;
        return;
    }
    frame_has_value_[depth_ - 1U] = true;
    if (frames_[depth_ - 1U] == Frame::object_awaiting_value) frames_[depth_ - 1U] = Frame::object_awaiting_key;
}

void Writer::open(const Frame frame, const char opener) noexcept {
    if (!before_value()) return;
    if (depth_ == writer_depth_ceiling) {
        fail(WriteError::depth_exceeded);
        return;
    }
    const char text[1] = {opener};
    append(std::string_view(text, 1U));
    frames_[depth_] = frame;
    frame_has_value_[depth_] = false;
    depth_ += 1U;
}

void Writer::close(const bool object, const char closer) noexcept {
    if (failure_ != WriteError::none) return;
    if (depth_ == 0U) {
        fail(WriteError::misuse);
        return;
    }
    const Frame frame = frames_[depth_ - 1U];
    const bool matches = object ? frame == Frame::object_awaiting_key : frame == Frame::array;
    if (!matches) {
        fail(WriteError::misuse);
        return;
    }
    const char text[1] = {closer};
    append(std::string_view(text, 1U));
    depth_ -= 1U;
    after_value();
}

void Writer::begin_object() noexcept { open(Frame::object_awaiting_key, '{'); }

void Writer::end_object() noexcept { close(true, '}'); }

void Writer::begin_array() noexcept { open(Frame::array, '['); }

void Writer::end_array() noexcept { close(false, ']'); }

void Writer::key(const std::string_view name) noexcept {
    if (failure_ != WriteError::none) return;
    if (depth_ == 0U || frames_[depth_ - 1U] != Frame::object_awaiting_key) {
        fail(WriteError::misuse);
        return;
    }
    if (frame_has_value_[depth_ - 1U]) append(",");
    append_quoted(name, false);
    append(":");
    frames_[depth_ - 1U] = Frame::object_awaiting_value;
}

void Writer::null_value() noexcept {
    if (!before_value()) return;
    append("null");
    after_value();
}

void Writer::boolean(const bool value) noexcept {
    if (!before_value()) return;
    append(value ? std::string_view("true") : std::string_view("false"));
    after_value();
}

void Writer::integer(const std::int64_t value) noexcept {
    if (!before_value()) return;
    char digits[24];
    const std::to_chars_result written = std::to_chars(digits, digits + sizeof(digits), value);
    append(std::string_view(digits, static_cast<std::size_t>(written.ptr - digits)));
    after_value();
}

void Writer::unsigned_integer(const std::uint64_t value) noexcept {
    if (!before_value()) return;
    char digits[24];
    const std::to_chars_result written = std::to_chars(digits, digits + sizeof(digits), value);
    append(std::string_view(digits, static_cast<std::size_t>(written.ptr - digits)));
    after_value();
}

void Writer::number(const double value) noexcept {
    if (failure_ != WriteError::none) return;
    if (!std::isfinite(value)) {
        fail(WriteError::invalid_number);
        return;
    }
    if (!before_value()) return;
    // The shortest round-trip form is at most 24 characters
    // ("-2.2250738585072014e-308").
    char digits[32];
    const std::to_chars_result written = std::to_chars(digits, digits + sizeof(digits), value);
    if (written.ec != std::errc{}) {
        fail(WriteError::invalid_number);
        return;
    }
    append(std::string_view(digits, static_cast<std::size_t>(written.ptr - digits)));
    after_value();
}

void Writer::number_text(const std::string_view text) noexcept {
    if (failure_ != WriteError::none) return;
    if (!number_grammar(text)) {
        fail(WriteError::invalid_number);
        return;
    }
    if (!before_value()) return;
    append(text);
    after_value();
}

void Writer::string(const std::string_view value) noexcept {
    if (!before_value()) return;
    append_quoted(value, false);
    after_value();
}

void Writer::string_replacing(const std::string_view value) noexcept {
    if (!before_value()) return;
    append_quoted(value, true);
    after_value();
}

void Writer::member_string(const std::string_view name, const std::string_view value) noexcept {
    key(name);
    string(value);
}

void Writer::member_integer(const std::string_view name, const std::int64_t value) noexcept {
    key(name);
    integer(value);
}

void Writer::member_boolean(const std::string_view name, const bool value) noexcept {
    key(name);
    boolean(value);
}

void Writer::append_quoted(const std::string_view text, const bool replace_ill_formed) noexcept {
    append("\"");
    std::size_t plain_start = 0U;
    std::size_t at = 0U;
    while (at < text.size() && failure_ == WriteError::none) {
        const unsigned char lead = static_cast<unsigned char>(text[at]);
        const bool plain_ascii = lead >= 0x20U && lead < 0x7FU && lead != '"' && lead != '\\';
        if (plain_ascii) {
            at += 1U;
            continue;
        }
        if (lead >= 0x80U) {
            const std::size_t length = sequence_length(text, at);
            const bool line_separator = length == 3U && lead == 0xE2U &&
                                        static_cast<unsigned char>(text[at + 1U]) == 0x80U &&
                                        (static_cast<unsigned char>(text[at + 2U]) == 0xA8U ||
                                         static_cast<unsigned char>(text[at + 2U]) == 0xA9U);
            if (length != 0U && !line_separator) {
                at += length;
                continue;
            }
            append(text.substr(plain_start, at - plain_start));
            if (line_separator) {
                const bool paragraph = static_cast<unsigned char>(text[at + 2U]) == 0xA9U;
                append(paragraph ? std::string_view("\\u2029") : std::string_view("\\u2028"));
                at += 3U;
            } else if (replace_ill_formed) {
                append("\xEF\xBF\xBD");
                at += 1U;
            } else {
                fail(WriteError::invalid_utf8);
                return;
            }
            plain_start = at;
            continue;
        }
        append(text.substr(plain_start, at - plain_start));
        switch (lead) {
        case '"':
            append("\\\"");
            break;
        case '\\':
            append("\\\\");
            break;
        case '\b':
            append("\\b");
            break;
        case '\f':
            append("\\f");
            break;
        case '\n':
            append("\\n");
            break;
        case '\r':
            append("\\r");
            break;
        case '\t':
            append("\\t");
            break;
        default: {
            // The other controls and U+007F.
            const char escaped[6] = {'\\', 'u', '0', '0', hex_digits[lead >> 4U], hex_digits[lead & 0x0FU]};
            append(std::string_view(escaped, 6U));
            break;
        }
        }
        at += 1U;
        plain_start = at;
    }
    append(text.substr(plain_start, at - plain_start));
    append("\"");
}

void Writer::copy(const Document& document, const ValueRef value) noexcept {
    // Walk the subtree's nodes in tape order. Closers are due where a
    // container's subtree ends: each open container's end index is kept on
    // a stack bounded by the writer's own depth ceiling.
    const std::span<const Node> nodes = document.nodes();
    const std::uint32_t end = document.subtree_end(value);
    std::uint32_t ends[writer_depth_ceiling];
    bool objects[writer_depth_ceiling];
    std::uint32_t open = 0U;
    std::uint32_t index = value.index;
    while (failure_ == WriteError::none) {
        while (open != 0U && ends[open - 1U] == index) {
            if (objects[open - 1U]) {
                end_object();
            } else {
                end_array();
            }
            open -= 1U;
        }
        if (index == end) break;
        const Node& node = nodes[index];
        switch (node.kind) {
        case NodeKind::null_value:
            null_value();
            break;
        case NodeKind::false_value:
            boolean(false);
            break;
        case NodeKind::true_value:
            boolean(true);
            break;
        case NodeKind::number:
            number_text(document.node_text(node));
            break;
        case NodeKind::string:
            string(document.node_text(node));
            break;
        case NodeKind::name:
            key(document.node_text(node));
            break;
        case NodeKind::array:
        case NodeKind::object: {
            if (open == writer_depth_ceiling) {
                fail(WriteError::depth_exceeded);
                return;
            }
            const bool object = node.kind == NodeKind::object;
            if (object) {
                begin_object();
            } else {
                begin_array();
            }
            ends[open] = node.offset;
            objects[open] = object;
            open += 1U;
            break;
        }
        default:
            fail(WriteError::misuse);
            return;
        }
        index += 1U;
    }
}

bool Writer::complete() const noexcept {
    const bool whole = depth_ == 0U && top_written_;
    return whole;
}

WriteError Writer::error() const noexcept {
    if (failure_ != WriteError::none) return failure_;
    if (!complete()) return WriteError::misuse;
    return WriteError::none;
}

void Writer::reset() noexcept {
    failure_ = WriteError::none;
    depth_ = 0U;
    top_written_ = false;
}

} // namespace stx_json
