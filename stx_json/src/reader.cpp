// The reader (json.hpp): prepare's copy-and-count, the node bound, and one
// flat state machine over the arena that writes the tape.

#include "stx_json/json.hpp"

#include "scan.hpp"

#include "stxlib/simd.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>

namespace stx_json {

namespace {

using detail::Frame;
using detail::Node;
using detail::NodeKind;

// Members of an object checked for a repeated name as each name is read;
// a larger object is checked once more, all of it, when it closes.
constexpr std::uint32_t small_object_members = 8U;

// The largest input a document can index (offsets are 32-bit, and one past
// the end must fit).
constexpr std::size_t largest_input = std::numeric_limits<std::uint32_t>::max() - 1U;

[[nodiscard]] bool limits_valid(const Limits& limits) noexcept {
    const bool valid = limits.depth != 0U && limits.depth <= depth_ceiling && limits.values != 0U &&
                       limits.members != 0U && limits.number_bytes != 0U;
    return valid;
}

[[nodiscard]] std::size_t round_up_to_block(const std::size_t bytes) noexcept {
    const std::size_t rounded = (bytes + block_alignment - 1U) / block_alignment * block_alignment;
    return rounded;
}

// Where the node block's three tables start, and its size: the frames
// (Limits::depth of them), the nodes, then the name scratch (u32 each).
struct BlockLayout final {
    std::size_t frames_offset{0U};
    std::size_t nodes_offset{0U};
    std::size_t scratch_offset{0U};
    std::size_t bytes{0U};
};

[[nodiscard]] BlockLayout layout_for(const std::uint32_t depth, const std::size_t node_capacity,
                                     const std::size_t scratch_capacity) noexcept {
    BlockLayout layout{};
    layout.frames_offset = 0U;
    layout.nodes_offset = static_cast<std::size_t>(depth) * sizeof(Frame);
    layout.scratch_offset = layout.nodes_offset + node_capacity * sizeof(Node);
    layout.bytes = round_up_to_block(layout.scratch_offset + scratch_capacity * sizeof(std::uint32_t));
    return layout;
}

// The node bound (DESIGN.md): a parse of an n-byte input, valid or not,
// writes at most
//   - 1 + (bytes that are '[', '{', ',' or ':'): every node but the root
//     is written just after one of them;
//   - (n + 1 + depth) / 2 + 1: every node takes a byte of its own and,
//     apart from the root, each container's first child and each open
//     container's missing closer, a separator byte too;
//   - 2 * values + 1: a name only comes before a value (the last may be
//     left without one by a failure).
[[nodiscard]] std::size_t node_capacity_for(const std::size_t input_bytes, const std::size_t node_bytes,
                                            const Limits& limits) noexcept {
    const std::size_t by_structure = node_bytes + 1U;
    const std::size_t by_size = (input_bytes + 1U + static_cast<std::size_t>(limits.depth)) / 2U + 1U;
    const std::size_t by_values = static_cast<std::size_t>(limits.values) * 2U + 1U;
    const std::size_t capacity = std::min(by_structure, std::min(by_size, by_values));
    return capacity;
}

// Names one object can hold, all objects together bounding it: one per
// colon, and no more than there are values.
[[nodiscard]] std::size_t scratch_capacity_for(const std::size_t colon_bytes, const Limits& limits,
                                               const Options& options) noexcept {
    if (options.duplicates != Duplicates::refuse || colon_bytes <= small_object_members) return 0U;
    const std::size_t capacity = std::min(colon_bytes, static_cast<std::size_t>(limits.values));
    return capacity;
}

// ---- UTF-8 and positions ----------------------------------------------------

// The length of the well-formed UTF-8 sequence at `at` (1 to 4), or 0 when
// the bytes there are ill-formed (Unicode 15, table 3-7: no overlong form,
// no surrogate, nothing above U+10FFFF, no truncation).
[[nodiscard]] std::size_t utf8_sequence_length(const char* const bytes, const std::size_t at,
                                               const std::size_t end) noexcept {
    const unsigned char lead = static_cast<unsigned char>(bytes[at]);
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
    if (end - at < length) return 0U;
    const unsigned char second = static_cast<unsigned char>(bytes[at + 1U]);
    if (second < second_low || second > second_high) return 0U;
    for (std::size_t index = 2U; index < length; ++index) {
        const unsigned char follower = static_cast<unsigned char>(bytes[at + index]);
        if ((follower & 0xC0U) != 0x80U) return 0U;
    }
    return length;
}

// The line and column of `offset` in `text` (SourcePosition's rules).
[[nodiscard]] SourcePosition position_of(const std::string_view text, const std::size_t offset) noexcept {
    SourcePosition position{};
    position.byte_offset = offset;
    position.line = 1U;
    position.column = 1U;
    std::size_t index = 0U;
    while (index < offset && index < text.size()) {
        const char character = text[index];
        if (character == '\r' || character == '\n') {
            const bool pair = character == '\r' && index + 1U < text.size() && text[index + 1U] == '\n';
            index += pair ? 2U : 1U;
            position.line += 1U;
            position.column = 1U;
            continue;
        }
        const std::size_t length = utf8_sequence_length(text.data(), index, text.size());
        index += length == 0U ? 1U : length;
        position.column += 1U;
    }
    return position;
}

[[nodiscard]] ReadFailure failure_at(const Error error, const SourcePosition position) noexcept {
    ReadFailure failure{};
    failure.error = error;
    failure.position = position;
    return failure;
}

[[nodiscard]] ReadFailure no_failure() noexcept {
    const ReadFailure failure{};
    return failure;
}

// ---- the tape writer --------------------------------------------------------

[[nodiscard]] bool json_whitespace(const unsigned char byte) noexcept {
    const bool space = byte == ' ' || byte == '\n' || byte == '\r' || byte == '\t';
    return space;
}

[[nodiscard]] bool decimal_digit(const unsigned char byte) noexcept {
    const bool digit = byte >= '0' && byte <= '9';
    return digit;
}

[[nodiscard]] int hex_value(const unsigned char byte) noexcept {
    if (byte >= '0' && byte <= '9') return static_cast<int>(byte - '0');
    if (byte >= 'a' && byte <= 'f') return static_cast<int>(byte - 'a') + 10;
    if (byte >= 'A' && byte <= 'F') return static_cast<int>(byte - 'A') + 10;
    return -1;
}

// Orders a large object's names by their decoded bytes, then by position,
// so a repeated name's occurrences sit together, earliest first.
struct NameOrder final {
    const Node* nodes{nullptr};
    const char* arena{nullptr};

    [[nodiscard]] bool operator()(const std::uint32_t left, const std::uint32_t right) const noexcept {
        const Node& left_node = nodes[left];
        const Node& right_node = nodes[right];
        const std::string_view left_text(arena + left_node.offset, left_node.bytes);
        const std::string_view right_text(arena + right_node.offset, right_node.bytes);
        const int order = left_text.compare(right_text);
        if (order != 0) return order < 0;
        return left < right;
    }
};

// What the state machine expects next.
enum class Step : std::uint8_t {
    value = 0,
    name = 1,
    after_value = 2,
    done = 3,
};

template <typename ScanPolicy>
class TapeWriter final {
public:
    TapeWriter(char* const arena, const std::size_t size, const Limits& limits, const Options& options,
               Frame* const frames, Node* const nodes, const std::size_t node_capacity,
               std::uint32_t* const scratch, const std::size_t scratch_capacity) noexcept
        : arena_(arena), size_(size), limits_(limits), options_(options), frames_(frames), nodes_(nodes),
          node_capacity_(node_capacity), scratch_(scratch), scratch_capacity_(scratch_capacity) {}

    // Reads the whole input. Error::none with node_count() nodes written,
    // or the error and error_offset().
    [[nodiscard]] Error run() noexcept {
        Step step = Step::value;
        while (true) {
            Error error = Error::none;
            switch (step) {
            case Step::value:
                error = read_value(step);
                break;
            case Step::name:
                error = read_name(step);
                break;
            case Step::after_value:
                error = read_after_value(step);
                break;
            case Step::done:
                return Error::none;
            default:
                return fail(Error::internal, at_);
            }
            if (error != Error::none) return error;
        }
    }

    [[nodiscard]] std::uint32_t node_count() const noexcept { return count_; }
    [[nodiscard]] std::size_t error_offset() const noexcept { return error_offset_; }

private:
    [[nodiscard]] unsigned char byte(const std::size_t at) const noexcept {
        return static_cast<unsigned char>(arena_[at]);
    }

    [[nodiscard]] Error fail(const Error error, const std::size_t at) noexcept {
        error_offset_ = at;
        return error;
    }

    void skip_whitespace() noexcept {
        while (at_ < size_ && json_whitespace(byte(at_))) at_ += 1U;
    }

    // Adds a node and, unless it is a name, links it into the open
    // container as its next child. False past the node bound, which the
    // block's size rules out (DESIGN.md): reaching it is a defect.
    [[nodiscard]] bool add_node(const NodeKind kind, const std::uint32_t offset, const std::uint32_t bytes,
                                std::uint8_t flags) noexcept {
        if (count_ == node_capacity_) return false;
        const std::uint32_t index = count_;
        count_ += 1U;
        if (kind != NodeKind::name && depth_ != 0U) {
            Frame& parent = frames_[depth_ - 1U];
            if (parent.last_child != 0U) nodes_[parent.last_child].next = index;
            parent.last_child = index;
            parent.members += 1U;
            if (parent.kind == NodeKind::object) flags = static_cast<std::uint8_t>(flags | detail::node_member);
        }
        Node& node = nodes_[index];
        node.offset = offset;
        node.bytes = bytes;
        node.next = 0U;
        node.kind = kind;
        node.flags = flags;
        node.reserved = 0U;
        return true;
    }

    // The value the state machine needs: a container opens, a scalar is
    // read whole.
    [[nodiscard]] Error read_value(Step& step) noexcept {
        skip_whitespace();
        if (at_ == size_) return fail(Error::unexpected_end, at_);
        if (depth_ + 1U > limits_.depth) return fail(Error::depth_exceeded, at_);
        if (values_ == limits_.values) return fail(Error::value_limit_exceeded, at_);
        values_ += 1U;
        const unsigned char first = byte(at_);
        if (first == '{' || first == '[') {
            const NodeKind kind = first == '{' ? NodeKind::object : NodeKind::array;
            const std::uint32_t index = count_;
            if (!add_node(kind, 0U, 0U, 0U)) return fail(Error::internal, at_);
            Frame& frame = frames_[depth_];
            frame.container = index;
            frame.last_child = 0U;
            frame.members = 0U;
            frame.kind = kind;
            depth_ += 1U;
            at_ += 1U;
            skip_whitespace();
            if (at_ == size_) return fail(Error::unexpected_end, at_);
            const unsigned char closer = kind == NodeKind::object ? '}' : ']';
            if (byte(at_) == closer) {
                at_ += 1U;
                step = Step::after_value;
                const Error closed = close_container();
                return closed;
            }
            step = kind == NodeKind::object ? Step::name : Step::value;
            return Error::none;
        }
        step = Step::after_value;
        if (first == '"') {
            const Error read = read_string(NodeKind::string);
            return read;
        }
        if (first == '-' || decimal_digit(first)) {
            const Error read = read_number();
            return read;
        }
        if (first == 't') {
            const Error read = read_literal("true", NodeKind::true_value);
            return read;
        }
        if (first == 'f') {
            const Error read = read_literal("false", NodeKind::false_value);
            return read;
        }
        if (first == 'n') {
            const Error read = read_literal("null", NodeKind::null_value);
            return read;
        }
        return fail(Error::syntax_error, at_);
    }

    // After a value: the end of the document, a separator, or its
    // container's closer.
    [[nodiscard]] Error read_after_value(Step& step) noexcept {
        skip_whitespace();
        if (depth_ == 0U) {
            if (at_ != size_) return fail(Error::content_after_value, at_);
            step = Step::done;
            return Error::none;
        }
        if (at_ == size_) return fail(Error::unexpected_end, at_);
        const Frame& frame = frames_[depth_ - 1U];
        const unsigned char next = byte(at_);
        if (next == ',') {
            at_ += 1U;
            if (frame.members >= limits_.members) return fail(Error::member_limit_exceeded, at_);
            step = frame.kind == NodeKind::object ? Step::name : Step::value;
            return Error::none;
        }
        const unsigned char closer = frame.kind == NodeKind::object ? '}' : ']';
        if (next != closer) return fail(Error::syntax_error, at_);
        at_ += 1U;
        step = Step::after_value;
        const Error closed = close_container();
        return closed;
    }

    // A member's name, unrepeated in a small object, and its ':'.
    [[nodiscard]] Error read_name(Step& step) noexcept {
        skip_whitespace();
        if (at_ == size_) return fail(Error::unexpected_end, at_);
        if (byte(at_) != '"') return fail(Error::syntax_error, at_);
        const std::size_t quote = at_;
        const std::uint32_t name = count_;
        const Error read = read_string(NodeKind::name);
        if (read != Error::none) return read;
        const Frame& frame = frames_[depth_ - 1U];
        if (options_.duplicates == Duplicates::refuse && frame.members < small_object_members &&
            repeats_earlier_name(frame, name)) {
            return fail(Error::duplicate_name, quote);
        }
        skip_whitespace();
        if (at_ == size_) return fail(Error::unexpected_end, at_);
        if (byte(at_) != ':') return fail(Error::syntax_error, at_);
        at_ += 1U;
        step = Step::value;
        return Error::none;
    }

    [[nodiscard]] std::string_view node_text(const std::uint32_t index) const noexcept {
        const Node& node = nodes_[index];
        const std::string_view text(arena_ + node.offset, node.bytes);
        return text;
    }

    // Whether name node `name` repeats a name of the object's members so
    // far (each the node before its value).
    [[nodiscard]] bool repeats_earlier_name(const Frame& frame, const std::uint32_t name) const noexcept {
        const std::string_view text = node_text(name);
        std::uint32_t value = frame.members == 0U ? 0U : frame.container + 2U;
        while (value != 0U) {
            if (node_text(value - 1U) == text) return true;
            value = nodes_[value].next;
        }
        return false;
    }

    // Closes the top container: its end and count, and a large object's
    // check for a repeated name.
    [[nodiscard]] Error close_container() noexcept {
        const Frame& frame = frames_[depth_ - 1U];
        Node& container = nodes_[frame.container];
        container.offset = count_;
        container.bytes = frame.members;
        if (frame.kind == NodeKind::object && options_.duplicates == Duplicates::refuse &&
            frame.members > small_object_members) {
            const Error checked = check_large_object(frame);
            if (checked != Error::none) return checked;
        }
        depth_ -= 1U;
        return Error::none;
    }

    // Sorts the object's names into the scratch table and reports the
    // earliest second occurrence of any name.
    [[nodiscard]] Error check_large_object(const Frame& frame) noexcept {
        if (frame.members > scratch_capacity_) return fail(Error::internal, at_);
        std::uint32_t filled = 0U;
        std::uint32_t value = frame.container + 2U;
        while (value != 0U) {
            scratch_[filled] = value - 1U;
            filled += 1U;
            value = nodes_[value].next;
        }
        NameOrder order{};
        order.nodes = nodes_;
        order.arena = arena_;
        std::sort(scratch_, scratch_ + filled, order);
        std::uint32_t earliest_repeat = 0U;
        for (std::uint32_t index = 1U; index < filled; ++index) {
            const std::uint32_t earlier = scratch_[index - 1U];
            const std::uint32_t later = scratch_[index];
            if (node_text(earlier) != node_text(later)) continue;
            if (earliest_repeat == 0U || later < earliest_repeat) earliest_repeat = later;
        }
        if (earliest_repeat == 0U) return Error::none;
        // A name's decoded text starts just after its opening quote.
        return fail(Error::duplicate_name, nodes_[earliest_repeat].offset - 1U);
    }

    [[nodiscard]] Error read_literal(const std::string_view literal, const NodeKind kind) noexcept {
        if (size_ - at_ < literal.size() || std::memcmp(arena_ + at_, literal.data(), literal.size()) != 0) {
            return fail(Error::invalid_literal, at_);
        }
        if (!add_node(kind, 0U, 0U, 0U)) return fail(Error::internal, at_);
        at_ += literal.size();
        return Error::none;
    }

    [[nodiscard]] Error read_number() noexcept {
        const std::size_t start = at_;
        std::uint8_t flags = detail::node_integral;
        if (byte(at_) == '-') {
            flags = static_cast<std::uint8_t>(flags | detail::node_negative);
            at_ += 1U;
        }
        if (at_ == size_) return fail(Error::invalid_number, at_);
        if (byte(at_) == '0') {
            at_ += 1U;
        } else if (decimal_digit(byte(at_))) {
            while (at_ < size_ && decimal_digit(byte(at_))) at_ += 1U;
        } else {
            return fail(Error::invalid_number, at_);
        }
        if (at_ < size_ && byte(at_) == '.') {
            flags = static_cast<std::uint8_t>(flags & ~detail::node_integral);
            at_ += 1U;
            if (at_ == size_ || !decimal_digit(byte(at_))) return fail(Error::invalid_number, at_);
            while (at_ < size_ && decimal_digit(byte(at_))) at_ += 1U;
        }
        if (at_ < size_ && (byte(at_) == 'e' || byte(at_) == 'E')) {
            flags = static_cast<std::uint8_t>(flags & ~detail::node_integral);
            at_ += 1U;
            if (at_ < size_ && (byte(at_) == '+' || byte(at_) == '-')) at_ += 1U;
            if (at_ == size_ || !decimal_digit(byte(at_))) return fail(Error::invalid_number, at_);
            while (at_ < size_ && decimal_digit(byte(at_))) at_ += 1U;
        }
        const std::size_t length = at_ - start;
        if (length > limits_.number_bytes) return fail(Error::number_too_long, start);
        if (!add_node(NodeKind::number, static_cast<std::uint32_t>(start), static_cast<std::uint32_t>(length), flags)) {
            return fail(Error::internal, start);
        }
        return Error::none;
    }

    // Four hexadecimal digits at `at`; -1 with the error offset set when
    // they are not there.
    [[nodiscard]] int read_hex4(const std::size_t at) noexcept {
        if (size_ - at < 4U) {
            error_offset_ = at;
            return -1;
        }
        int value = 0;
        for (std::size_t index = 0U; index < 4U; ++index) {
            const int digit = hex_value(byte(at + index));
            if (digit < 0) {
                error_offset_ = at + index;
                return -1;
            }
            value = value * 16 + digit;
        }
        return value;
    }

    // The escape at `read` (its backslash), decoded and written at `write`;
    // both advance. `start` is where the string's decoded text begins.
    [[nodiscard]] Error read_escape(std::size_t& read, std::size_t& write, const std::size_t start) noexcept {
        const std::size_t escape = read;
        if (escape + 1U == size_) return fail(Error::unexpected_end, escape + 1U);
        char decoded[4] = {0, 0, 0, 0};
        std::size_t length = 1U;
        std::size_t consumed = 2U;
        const unsigned char letter = byte(escape + 1U);
        switch (letter) {
        case '"':
            decoded[0] = '"';
            break;
        case '\\':
            decoded[0] = '\\';
            break;
        case '/':
            decoded[0] = '/';
            break;
        case 'b':
            decoded[0] = '\b';
            break;
        case 'f':
            decoded[0] = '\f';
            break;
        case 'n':
            decoded[0] = '\n';
            break;
        case 'r':
            decoded[0] = '\r';
            break;
        case 't':
            decoded[0] = '\t';
            break;
        case 'u': {
            const int first = read_hex4(escape + 2U);
            if (first < 0) return Error::invalid_escape;
            std::uint32_t scalar = static_cast<std::uint32_t>(first);
            consumed = 6U;
            if (scalar >= 0xDC00U && scalar <= 0xDFFFU) return fail(Error::invalid_unicode_escape, escape);
            if (scalar >= 0xD800U && scalar <= 0xDBFFU) {
                const std::size_t pair = escape + 6U;
                if (size_ - pair < 2U || byte(pair) != '\\' || byte(pair + 1U) != 'u') {
                    return fail(Error::invalid_unicode_escape, escape);
                }
                const int second = read_hex4(pair + 2U);
                if (second < 0) return Error::invalid_escape;
                const std::uint32_t low = static_cast<std::uint32_t>(second);
                if (low < 0xDC00U || low > 0xDFFFU) return fail(Error::invalid_unicode_escape, escape);
                scalar = 0x10000U + ((scalar - 0xD800U) << 10U) + (low - 0xDC00U);
                consumed = 12U;
            }
            if (scalar == 0U && options_.refuse_nul) return fail(Error::nul_character, escape);
            if (scalar < 0x80U) {
                decoded[0] = static_cast<char>(scalar);
            } else if (scalar < 0x800U) {
                decoded[0] = static_cast<char>(0xC0U | (scalar >> 6U));
                decoded[1] = static_cast<char>(0x80U | (scalar & 0x3FU));
                length = 2U;
            } else if (scalar < 0x10000U) {
                decoded[0] = static_cast<char>(0xE0U | (scalar >> 12U));
                decoded[1] = static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU));
                decoded[2] = static_cast<char>(0x80U | (scalar & 0x3FU));
                length = 3U;
            } else {
                decoded[0] = static_cast<char>(0xF0U | (scalar >> 18U));
                decoded[1] = static_cast<char>(0x80U | ((scalar >> 12U) & 0x3FU));
                decoded[2] = static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU));
                decoded[3] = static_cast<char>(0x80U | (scalar & 0x3FU));
                length = 4U;
            }
            break;
        }
        default:
            return fail(Error::invalid_escape, escape);
        }
        if (write - start + length > limits_.string_bytes) return fail(Error::string_too_long, escape);
        // The escape's bytes are all read; its decoded form is never longer,
        // and write <= escape, so writing cannot reach unread input.
        std::memcpy(arena_ + write, decoded, length);
        write += length;
        read = escape + consumed;
        return Error::none;
    }

    // A string or name from its opening quote at at_, decoded in place:
    // its text moves down over the escapes' extra bytes, never past what is
    // still to be read.
    [[nodiscard]] Error read_string(const NodeKind kind) noexcept {
        const std::size_t start = at_ + 1U;
        std::size_t read = start;
        std::size_t write = start;
        while (true) {
            const std::size_t run_end = ScanPolicy::string_run(arena_, read, size_);
            const std::size_t run = run_end - read;
            if (run != 0U) {
                const std::size_t held = write - start;
                if (held + run > limits_.string_bytes) {
                    return fail(Error::string_too_long, read + (limits_.string_bytes - held));
                }
                if (write != read) std::memmove(arena_ + write, arena_ + read, run);
                write += run;
                read = run_end;
            }
            if (read == size_) return fail(Error::unexpected_end, read);
            const unsigned char stop = byte(read);
            if (stop == '"') break;
            if (stop == '\\') {
                const Error escaped = read_escape(read, write, start);
                if (escaped != Error::none) return escaped;
                continue;
            }
            if (stop == 0U) return fail(Error::nul_character, read);
            if (stop < 0x20U) return fail(Error::control_character, read);
            // At or above 0x80: UTF-8 sequences, while they continue.
            while (read < size_ && byte(read) >= 0x80U) {
                const std::size_t length = utf8_sequence_length(arena_, read, size_);
                if (length == 0U) return fail(Error::invalid_utf8, read);
                if (write - start + length > limits_.string_bytes) return fail(Error::string_too_long, read);
                if (write != read) std::memmove(arena_ + write, arena_ + read, length);
                write += length;
                read += length;
            }
        }
        at_ = read + 1U;
        const std::uint32_t offset = static_cast<std::uint32_t>(start);
        const std::uint32_t bytes = static_cast<std::uint32_t>(write - start);
        if (!add_node(kind, offset, bytes, 0U)) return fail(Error::internal, start - 1U);
        return Error::none;
    }

    char* arena_;
    std::size_t size_;
    const Limits& limits_;
    const Options& options_;
    Frame* frames_;
    Node* nodes_;
    std::size_t node_capacity_;
    std::uint32_t* scratch_;
    std::size_t scratch_capacity_;
    std::size_t at_{0U};
    std::uint32_t depth_{0U};
    std::uint32_t values_{0U};
    std::uint32_t count_{0U};
    std::size_t error_offset_{0U};
};

// The tape writer's outcome, kernel set chosen.
struct TapeOutcome final {
    Error error{Error::none};
    std::size_t error_offset{0U};
    std::uint32_t node_count{0U};
};

template <typename ScanPolicy>
[[nodiscard]] TapeOutcome write_tape(char* const arena, const std::size_t size, const Limits& limits,
                                     const Options& options, Frame* const frames, Node* const nodes,
                                     const std::size_t node_capacity, std::uint32_t* const scratch,
                                     const std::size_t scratch_capacity) noexcept {
    TapeWriter<ScanPolicy> writer(arena, size, limits, options, frames, nodes, node_capacity, scratch,
                                  scratch_capacity);
    TapeOutcome outcome{};
    outcome.error = writer.run();
    outcome.error_offset = writer.error_offset();
    outcome.node_count = writer.node_count();
    return outcome;
}

[[nodiscard]] bool use_vector_scan(const Options& options) noexcept {
    if (options.scan == Scan::scalar) return false;
    const bool vector = stxlib::simd::selected_level() >= stxlib::simd::Level::vector128;
    return vector;
}

} // namespace

std::size_t read_bytes_bound(const std::size_t input_bytes, const Limits& limits) noexcept {
    if (!limits_valid(limits)) return 0U;
    // Every byte may introduce a node, and every byte may be a colon.
    const std::size_t nodes = node_capacity_for(input_bytes, input_bytes, limits);
    Options refusing{};
    refusing.duplicates = Duplicates::refuse;
    const std::size_t scratch = scratch_capacity_for(input_bytes, limits, refusing);
    const BlockLayout layout = layout_for(limits.depth, nodes, scratch);
    // read() gives an empty input a one-byte arena.
    const std::size_t arena = input_bytes == 0U ? 1U : input_bytes;
    const std::size_t bound = arena + layout.bytes;
    return bound;
}

ReadFailure Reader::prepare(const std::string_view text, const Limits& limits, const Options& options,
                            const std::span<char> arena) noexcept {
    if (stage_ != Stage::fresh) return failure_at(Error::misuse, SourcePosition{});
    stage_ = Stage::failed;
    if (!limits_valid(limits)) return failure_at(Error::invalid_limits, SourcePosition{});
    if (text.size() > limits.input_bytes || text.size() > largest_input) {
        SourcePosition position = position_of(text, 0U);
        position.byte_offset = std::min(limits.input_bytes, largest_input);
        return failure_at(Error::input_too_large, position);
    }
    if (arena.size() < text.size()) return failure_at(Error::block_too_small, SourcePosition{});
    if (text.size() >= 3U && text.substr(0U, 3U) == "\xEF\xBB\xBF") {
        return failure_at(Error::byte_order_mark, position_of(text, 0U));
    }
    detail::StructureCount counted{};
    if (!text.empty()) {
        if (use_vector_scan(options)) {
            counted = detail::VectorScan::copy_count(text.data(), arena.data(), text.size());
        } else {
            counted = detail::ScalarScan::copy_count(text.data(), arena.data(), text.size());
        }
    }
    text_ = text;
    limits_ = limits;
    options_ = options;
    arena_ = arena.data();
    node_capacity_ = node_capacity_for(text.size(), counted.node_bytes, limits);
    name_scratch_capacity_ = scratch_capacity_for(counted.colon_bytes, limits, options);
    node_block_bytes_ = layout_for(limits.depth, node_capacity_, name_scratch_capacity_).bytes;
    stage_ = Stage::prepared;
    return no_failure();
}

ReadFailure Reader::read(const std::span<std::byte> node_block, Document& document) noexcept {
    if (stage_ != Stage::prepared) return failure_at(Error::misuse, SourcePosition{});
    stage_ = Stage::failed;
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(node_block.data());
    if (node_block.size() < node_block_bytes_ || address % block_alignment != 0U) {
        return failure_at(Error::block_too_small, SourcePosition{});
    }
    const BlockLayout layout = layout_for(limits_.depth, node_capacity_, name_scratch_capacity_);
    std::byte* const base = node_block.data();
    Frame* const frames = reinterpret_cast<Frame*>(base + layout.frames_offset);
    Node* const nodes = reinterpret_cast<Node*>(base + layout.nodes_offset);
    std::uint32_t* const scratch = reinterpret_cast<std::uint32_t*>(base + layout.scratch_offset);
    TapeOutcome outcome{};
    if (use_vector_scan(options_)) {
        outcome = write_tape<detail::VectorScan>(arena_, text_.size(), limits_, options_, frames, nodes,
                                                 node_capacity_, scratch, name_scratch_capacity_);
    } else {
        outcome = write_tape<detail::ScalarScan>(arena_, text_.size(), limits_, options_, frames, nodes,
                                                 node_capacity_, scratch, name_scratch_capacity_);
    }
    if (outcome.error != Error::none) return failure_at(outcome.error, position_of(text_, outcome.error_offset));
    Document read_document{};
    read_document.nodes_ = std::span<const Node>(nodes, outcome.node_count);
    read_document.arena_ = arena_;
    read_document.bytes_held_ = text_.size() + node_block_bytes_;
    document = std::move(read_document);
    stage_ = Stage::read;
    return no_failure();
}

ReadResult read(const std::string_view text, const Limits& limits, const Options& options) noexcept {
    Reader reader{};
    // At least one byte, so an empty input still has an arena to point at.
    const std::size_t arena_bytes = text.empty() ? 1U : text.size();
    std::unique_ptr<char[]> arena(new (std::nothrow) char[arena_bytes]);
    if (!arena) return ReadResult::from_failure(failure_at(Error::out_of_memory, SourcePosition{}));
    const ReadFailure prepared = reader.prepare(text, limits, options, std::span<char>(arena.get(), arena_bytes));
    if (prepared.error != Error::none) return ReadResult::from_failure(prepared);
    const std::size_t chunks = reader.node_block_bytes() / block_alignment;
    std::unique_ptr<detail::Chunk[]> block(new (std::nothrow) detail::Chunk[chunks == 0U ? 1U : chunks]);
    if (!block) return ReadResult::from_failure(failure_at(Error::out_of_memory, SourcePosition{}));
    Document document{};
    const std::span<std::byte> node_block(reinterpret_cast<std::byte*>(block.get()), chunks * block_alignment);
    const ReadFailure read_failure = reader.read(node_block, document);
    if (read_failure.error != Error::none) return ReadResult::from_failure(read_failure);
    document.owned_arena_ = std::move(arena);
    document.owned_nodes_ = std::move(block);
    return ReadResult::from_document(std::move(document));
}

} // namespace stx_json
