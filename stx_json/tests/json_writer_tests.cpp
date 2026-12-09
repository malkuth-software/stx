// The writer by class: every escape (each control byte, the quote and
// backslash, U+007F, U+2028, U+2029), ill-formed UTF-8 refused or
// replaced, each structural misuse refused and kept as the first failure,
// numbers in the shortest round-trip form and non-finite ones refused, the
// byte limit, and copy() writing back what was read for documents of every
// shape (read, copy, read again: the same text).

#include "stx_json/json.hpp"
#include "stx_json/writer.hpp"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>

namespace {

using stx_json::Document;
using stx_json::ReadResult;
using stx_json::WriteError;
using stx_json::Writer;

int failures = 0;

void require(const bool condition, const std::string_view message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

std::string written_string(const std::string_view value) {
    std::string output{};
    Writer writer(output);
    writer.string(value);
    return writer.error() == WriteError::none ? output : std::string("<failed>");
}

void test_escapes() {
    require(written_string("plain") == "\"plain\"", "plain text is quoted");
    require(written_string("q\" b\\") == "\"q\\\" b\\\\\"", "quote and backslash");
    require(written_string("\b\f\n\r\t") == "\"\\b\\f\\n\\r\\t\"", "the short escapes");
    for (int byte = 0; byte < 0x20; ++byte) {
        const char raw[1] = {static_cast<char>(byte)};
        const std::string written = written_string(std::string_view(raw, 1U));
        const bool short_form = byte == '\b' || byte == '\f' || byte == '\n' || byte == '\r' || byte == '\t';
        const bool escaped = written.size() >= 4U && written[1] == '\\' && (short_form || written[2] == 'u');
        require(escaped, "control byte " + std::to_string(byte) + " is escaped");
    }
    require(written_string("\x7F") == "\"\\u007f\"", "U+007F is escaped");
    require(written_string("a\xE2\x80\xA8" "b\xE2\x80\xA9") == "\"a\\u2028b\\u2029\"", "line and paragraph separators");
    require(written_string("caf\xC3\xA9 \xF0\x9F\x98\x80") == "\"caf\xC3\xA9 \xF0\x9F\x98\x80\"", "UTF-8 passes as is");
    std::string output{};
    Writer refusing(output);
    refusing.string("a\xC3");
    require(refusing.error() == WriteError::invalid_utf8, "ill-formed UTF-8 is refused");
    std::string replaced{};
    Writer replacing(replaced);
    replacing.string_replacing("a\xC3(\xED\xA0\x80");
    require(replacing.error() == WriteError::none && replaced == "\"a\xEF\xBF\xBD(\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\"",
            "string_replacing writes U+FFFD per ill-formed byte");
}

void test_structure() {
    std::string output{};
    Writer writer(output);
    writer.begin_object();
    writer.member_string("name", "x");
    writer.member_integer("n", -3);
    writer.key("list");
    writer.begin_array();
    writer.boolean(true);
    writer.null_value();
    writer.unsigned_integer(18446744073709551615U);
    writer.end_array();
    writer.key("empty");
    writer.begin_object();
    writer.end_object();
    writer.end_object();
    require(writer.error() == WriteError::none && writer.complete() &&
                output == "{\"name\":\"x\",\"n\":-3,\"list\":[true,null,18446744073709551615],\"empty\":{}}",
            "a document writes compactly");

    std::string misuse_text{};
    Writer misuse(misuse_text);
    misuse.begin_object();
    misuse.integer(1);
    misuse.key("late");
    require(misuse.error() == WriteError::misuse, "a value where a name is due is misuse, and stays the failure");
    std::string second_text{};
    Writer second(second_text);
    second.integer(1);
    second.integer(2);
    require(second.error() == WriteError::misuse, "a second top-level value is misuse");
    std::string closer_text{};
    Writer closer(closer_text);
    closer.begin_array();
    closer.end_object();
    require(closer.error() == WriteError::misuse, "a mismatched closer is misuse");
    std::string open_text{};
    Writer open(open_text);
    open.begin_array();
    require(open.error() == WriteError::misuse && !open.complete(), "an open container is not complete");
    open.reset();
    open.integer(7);
    require(open.error() == WriteError::none, "reset starts a fresh value");
}

void test_numbers() {
    std::string output{};
    Writer writer(output);
    writer.begin_array();
    writer.number(0.1);
    writer.number(-0.0);
    writer.number(1e300);
    writer.number(5e-324);
    writer.number_text("-12.50e+3");
    writer.integer(std::numeric_limits<std::int64_t>::min());
    writer.end_array();
    require(writer.error() == WriteError::none &&
                output == "[0.1,-0,1e+300,5e-324,-12.50e+3,-9223372036854775808]",
            "numbers in the shortest form, number text as given");
    std::string nan_text{};
    Writer nan_writer(nan_text);
    nan_writer.number(std::nan(""));
    require(nan_writer.error() == WriteError::invalid_number, "NaN is refused");
    std::string bad_text{};
    Writer bad(bad_text);
    bad.number_text("01");
    require(bad.error() == WriteError::invalid_number, "number text is checked against the grammar");
}

void test_limit() {
    std::string output = "prefix";
    Writer writer(output, 10U);
    writer.string("abc");
    require(writer.error() == WriteError::output_too_large, "the byte limit counts the string's whole size");
}

void test_copy_round_trip() {
    const std::string_view documents[] = {
        "null",
        "[]",
        "{}",
        "\"a\\u0000\\n\\u2028\"",
        "[1,-2.5e-3,true,false,null,\"x\",[],{},[[[]]]]",
        "{\"a\":{\"b\":{\"c\":[1,{\"d\":\"e\"}]}},\"f\":[{}],\"g\":0}",
        "[[1,2],[3,[4,[5]]],{\"k\":[]}]",
    };
    for (const std::string_view text : documents) {
        const ReadResult first = stx_json::read(text);
        require(first.succeeded(), std::string("reads: ") + std::string(text));
        if (!first.succeeded()) continue;
        std::string written{};
        Writer writer(written);
        writer.copy(*first.document(), (*first.document()).root());
        require(writer.error() == WriteError::none, std::string("copies: ") + std::string(text));
        const ReadResult second = stx_json::read(written);
        std::string rewritten{};
        Writer rewriter(rewritten);
        if (second.succeeded()) rewriter.copy(*second.document(), (*second.document()).root());
        require(second.succeeded() && rewritten == written, std::string("copy is stable: ") + std::string(text));
    }
    const ReadResult nested = stx_json::read("{\"a\":[1,{\"b\":2}],\"c\":3}");
    if (nested.succeeded()) {
        const Document& document = *nested.document();
        std::string member{};
        Writer writer(member);
        writer.copy(document, *document.member(document.root(), "a"));
        require(writer.error() == WriteError::none && member == "[1,{\"b\":2}]", "copy writes one member's value");
    }
}

} // namespace

int main() {
    test_escapes();
    test_structure();
    test_numbers();
    test_limit();
    test_copy_round_trip();
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "stx_json writer tests passed\n";
    return 0;
}
