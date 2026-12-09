#pragma once

// stx_json::Writer: appends JSON text to a std::string the caller owns
// (house style, section 6: the caller holds the storage and sees its
// size). It checks structure as it goes: a name only directly inside an
// object and before each member's value, commas between values, containers
// closed in order, one top-level value. The first failure is kept, every
// later call does nothing, and error() reports it; the string then holds
// an unspecified prefix of the text.
//
// Strings are escaped per RFC 8259: '"', '\\' and U+0000 to U+001F (as \b,
// \f, \n, \r, \t or \u00XX), and U+007F, U+2028 and U+2029 as \u escapes,
// so the text never holds a raw line break or a character JavaScript reads
// as one and fits one line of a newline-delimited stream (MCP's stdio
// transport). Text must be well-formed UTF-8: string() refuses anything
// else, string_replacing() writes U+FFFD for each ill-formed sequence.
//
// Numbers: integers exactly; a double as the shortest text that reads back
// to it (std::to_chars), never in a locale's form; NaN and infinities are
// refused (JSON has neither). number_text() writes a number's text as
// read (Document::number_text), checked against the grammar, so values
// that need exactness pass through unchanged.
//
// Borrows `output`: declare the writer after the string.

#include "stx_json/json.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace stx_json {

enum class WriteError : std::uint8_t {
    none = 0,
    // A call out of order: a value where a name is due, a name outside an
    // object, a closer that does not match, a second top-level value.
    misuse = 1,
    // More than writer_depth_ceiling containers open.
    depth_exceeded = 2,
    // The text would pass the writer's byte limit.
    output_too_large = 3,
    // string() or key() given text that is not well-formed UTF-8.
    invalid_utf8 = 4,
    // number() given NaN or an infinity, or number_text() given text that
    // is not a JSON number.
    invalid_number = 5,
    // The string could not grow.
    out_of_memory = 6,
};

[[nodiscard]] std::string_view write_error_name(WriteError error) noexcept;

// The most containers a Writer keeps open: as deep as the reader goes.
inline constexpr std::uint32_t writer_depth_ceiling = depth_ceiling;

class Writer final {
public:
    // Appends to `output` (which may already hold text: the value begins
    // at its end) until it holds `byte_limit` bytes in all.
    explicit Writer(std::string& output, std::size_t byte_limit = static_cast<std::size_t>(-1)) noexcept;
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    Writer(Writer&&) = delete;
    Writer& operator=(Writer&&) = delete;
    ~Writer() = default;

    void begin_object() noexcept;
    void end_object() noexcept;
    void begin_array() noexcept;
    void end_array() noexcept;
    // The next member's name.
    void key(std::string_view name) noexcept;

    void null_value() noexcept;
    void boolean(bool value) noexcept;
    void integer(std::int64_t value) noexcept;
    void unsigned_integer(std::uint64_t value) noexcept;
    void number(double value) noexcept;
    void number_text(std::string_view text) noexcept;
    void string(std::string_view value) noexcept;
    void string_replacing(std::string_view value) noexcept;
    // `value` of `document`, written in document order from the tape (no
    // recursion; names and strings re-escaped, numbers as written).
    void copy(const Document& document, ValueRef value) noexcept;

    // key() then the value, for the common member.
    void member_string(std::string_view name, std::string_view value) noexcept;
    void member_integer(std::string_view name, std::int64_t value) noexcept;
    void member_boolean(std::string_view name, bool value) noexcept;

    // Whether one whole top-level value is written (every container closed).
    [[nodiscard]] bool complete() const noexcept;
    // The first failure; misuse when no failure happened but the value is
    // not complete; none once complete without failure.
    [[nodiscard]] WriteError error() const noexcept;
    // Starts over at the string's current end, forgetting structure and any
    // failure. The string is not touched.
    void reset() noexcept;

private:
    enum class Frame : std::uint8_t {
        object_awaiting_key = 0,
        object_awaiting_value = 1,
        array = 2,
    };

    // The comma and structural check before a value; false when the value
    // must not be written (a failure is recorded).
    [[nodiscard]] bool before_value() noexcept;
    void after_value() noexcept;
    void open(Frame frame, char opener) noexcept;
    void close(bool object, char closer) noexcept;
    void append(std::string_view text) noexcept;
    void append_quoted(std::string_view text, bool replace_ill_formed) noexcept;
    void fail(WriteError error) noexcept;

    std::string& output_;
    std::size_t byte_limit_;
    WriteError failure_{WriteError::none};
    std::uint32_t depth_{0U};
    // Whether the top level holds its value.
    bool top_written_{false};
    // Per open container: what comes next, and whether it holds a value yet.
    Frame frames_[writer_depth_ceiling]{};
    bool frame_has_value_[writer_depth_ceiling]{};
};

} // namespace stx_json
