// RFC 8259 conformance, production by production (sections 2 to 8): each
// production's accepted forms are read, and its near misses refused. The
// cases are generated over the whole byte range where a production names
// bytes (whitespace, string characters, escapes, UTF-8 leads), so a rule
// dropped or widened anywhere shows here.

#include "stx_json/json.hpp"

#include <iostream>
#include <string>
#include <string_view>

namespace {

using stx_json::Error;
using stx_json::Limits;
using stx_json::Options;
using stx_json::ReadResult;
using stx_json::Scan;

int failures = 0;

void require(const bool condition, const std::string_view message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

// Read under both kernel sets; both must agree.
bool accepted(const std::string& text) {
    Options scalar{};
    scalar.scan = Scan::scalar;
    const ReadResult selected = stx_json::read(text);
    const ReadResult reference = stx_json::read(text, Limits{}, scalar);
    if (selected.succeeded() != reference.succeeded()) {
        require(false, "the kernel sets disagree on: " + text);
    }
    return selected.succeeded();
}

void accept(const std::string& text, const std::string_view rule) {
    require(accepted(text), std::string(rule) + " accepts: " + text);
}

void refuse(const std::string& text, const std::string_view rule) {
    require(!accepted(text), std::string(rule) + " refuses: " + text);
}

// Section 2: ws = *( %x20 / %x09 / %x0A / %x0D ), around every structural
// character and the whole value; any other byte there is refused.
void test_whitespace() {
    for (int byte = 0; byte < 256; ++byte) {
        const char raw = static_cast<char>(byte);
        const bool space = byte == 0x20 || byte == 0x09 || byte == 0x0A || byte == 0x0D;
        const std::string w(1U, raw);
        const std::string document = w + "{" + w + "\"a\"" + w + ":" + w + "[" + w + "1" + w + "," + w + "2" + w +
                                     "]" + w + "}" + w;
        if (space) {
            accept(document, "ws");
        } else {
            refuse(document, "ws");
        }
    }
}

// Section 2: a JSON text is any serialized value (RFC 8259 dropped RFC
// 4627's object-or-array rule).
void test_values() {
    accept("null", "value");
    accept("true", "value");
    accept("false", "value");
    accept("0", "value");
    accept("\"\"", "value");
    accept("[]", "value");
    accept("{}", "value");
    refuse("nul", "literal");
    refuse("NULL", "literal");
    refuse("truee", "literal");
    refuse("[] []", "one value");
    refuse("", "one value");
}

// Section 4 and 5: members and elements.
void test_containers() {
    accept("{\"a\":1,\"b\":[2,{\"c\":null}]}", "object");
    accept("[[],[[]],{}]", "array");
    refuse("{\"a\"}", "member");
    refuse("{\"a\":}", "member");
    refuse("{,}", "object");
    refuse("[,]", "array");
    refuse("[1,,2]", "array");
    refuse("{\"a\":1 \"b\":2}", "object");
    refuse("[1}", "array");
    refuse("{\"a\":1]", "object");
    refuse("{1:1}", "member");
}

// Section 6: number = [ minus ] int [ frac ] [ exp ].
void test_numbers() {
    const std::string_view good[] = {"0", "-0", "1", "-1", "10", "0.5", "-0.5", "1e5", "1E5", "1e+5", "1e-5",
                                     "1.5e10", "123456789012345678901234567890", "0e0", "1E-0"};
    const std::string_view bad[] = {"01", "-01", "+1", ".5", "1.", "1.e5", "1e", "1e+", "-", "--1", "0x10",
                                    "1.5.5", "Infinity", "NaN", "-Infinity", "1_000", "0.e1", "2.", "1ee5"};
    for (const std::string_view text : good) accept("[" + std::string(text) + "]", "number");
    for (const std::string_view text : bad) refuse("[" + std::string(text) + "]", "number");
}

// Section 7: unescaped = %x20-21 / %x23-5B / %x5D-10FFFF; the escapes.
void test_strings() {
    for (int byte = 0; byte < 0x80; ++byte) {
        const std::string text = "\"" + std::string(1U, static_cast<char>(byte)) + "\"";
        if (byte == '"' || byte == '\\') continue;
        if (byte < 0x20) {
            refuse(text, "unescaped");
        } else {
            accept(text, "unescaped");
        }
    }
    for (int byte = 0; byte < 0x80; ++byte) {
        const std::string text = "\"\\" + std::string(1U, static_cast<char>(byte)) + "\"";
        const bool escape = byte == '"' || byte == '\\' || byte == '/' || byte == 'b' || byte == 'f' ||
                            byte == 'n' || byte == 'r' || byte == 't';
        if (escape) {
            accept(text, "escape");
        } else if (byte != 'u') {
            refuse(text, "escape");
        }
    }
    accept("\"\\u0041\\u00e9\\u20AC\\uD834\\uDD1E\\u0000\"", "\\u escape");
    refuse("\"\\u004\"", "\\u escape");
    refuse("\"\\u00G1\"", "\\u escape");
    refuse("\"\\U0041\"", "\\u escape");
    refuse("\"\\uD834\"", "surrogate pair");
    refuse("\"\\uDD1E\\uD834\"", "surrogate pair");
    refuse("\"\\uD834\\u0041\"", "surrogate pair");
    refuse("\"abc", "string");
}

// Section 8.1: UTF-8. Every lead byte with a well-formed and an ill-formed
// continuation.
void test_utf8() {
    for (int lead = 0x80; lead < 0x100; ++lead) {
        const char first = static_cast<char>(lead);
        std::string well{};
        bool expected = true;
        if (lead >= 0xC2 && lead <= 0xDF) {
            well = std::string(1U, first) + "\x80";
        } else if (lead == 0xE0) {
            well = std::string(1U, first) + "\xA0\x80";
        } else if ((lead >= 0xE1 && lead <= 0xEC) || lead == 0xEE || lead == 0xEF) {
            well = std::string(1U, first) + "\x80\x80";
        } else if (lead == 0xED) {
            well = std::string(1U, first) + "\x80\x80";
        } else if (lead == 0xF0) {
            well = std::string(1U, first) + "\x90\x80\x80";
        } else if (lead >= 0xF1 && lead <= 0xF3) {
            well = std::string(1U, first) + "\x80\x80\x80";
        } else if (lead == 0xF4) {
            well = std::string(1U, first) + "\x80\x80\x80";
        } else {
            well = std::string(1U, first) + "\x80";
            expected = false;
        }
        if (expected) {
            accept("\"" + well + "\"", "UTF-8");
            refuse("\"" + std::string(1U, first) + "A\"", "UTF-8 continuation");
        } else {
            refuse("\"" + well + "\"", "UTF-8 lead");
        }
    }
    refuse("\"\xE0\x80\x80\"", "overlong");
    refuse("\"\xED\xA0\x80\"", "encoded surrogate");
    refuse("\"\xF4\x90\x80\x80\"", "above U+10FFFF");
    refuse("\"\xF0\x9D\x84\"", "truncated");
    refuse("\xEF\xBB\xBF\"a\"", "byte order mark");
}

} // namespace

int main() {
    test_whitespace();
    test_values();
    test_containers();
    test_numbers();
    test_strings();
    test_utf8();
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "stx_json RFC 8259 tests passed\n";
    return 0;
}
