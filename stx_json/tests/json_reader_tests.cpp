// The reader's classes of behaviour: every refusal named at its first byte
// (the table below is GUI.Forms' reader's, whose callers rely on it), each
// limit, in-place string decoding at every position relative to the scan
// kernels' 16-byte steps under both kernel sets, repeated names in small
// and large objects, the tape's links, and the Reader's steps.

#include "stx_json/json.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using stx_json::Document;
using stx_json::Duplicates;
using stx_json::Error;
using stx_json::Kind;
using stx_json::Limits;
using stx_json::Options;
using stx_json::ReadFailure;
using stx_json::ReadResult;
using stx_json::Scan;
using stx_json::ValueRef;

int failures = 0;

void require(const bool condition, const std::string_view message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

Options scalar_options() {
    Options options{};
    options.scan = Scan::scalar;
    return options;
}

// The failure of a read, or none for a success.
Error error_of(const ReadResult& result) {
    const ReadFailure* const failure = result.failure();
    if (failure == nullptr) return Error::none;
    return (*failure).error;
}

std::size_t offset_of(const ReadResult& result) {
    const ReadFailure* const failure = result.failure();
    if (failure == nullptr) return 0U;
    return (*failure).position.byte_offset;
}

void test_documents() {
    const ReadResult read = stx_json::read(
        "{\n  \"format\": \"gui-forms-theme/1\",\n  \"sheets\": [{\"path\": \"a.theme.css\", \"n\": -12.5e+3}],\n"
        "  \"flags\": [true, false, null], \"empty\": {}, \"none\": []\n}\n");
    require(read.succeeded(), "an object reads");
    if (!read.succeeded()) return;
    const Document& document = *read.document();
    const ValueRef root = document.root();
    require(document.kind(root) == Kind::object && document.size(root) == 5U, "the root is an object of five");
    const std::optional<ValueRef> format = document.member(root, "format");
    require(format.has_value() && document.string(*format) == std::optional<std::string_view>("gui-forms-theme/1"),
            "a string member reads");
    const std::optional<ValueRef> sheets = document.member(root, "sheets");
    require(sheets.has_value() && document.kind(*sheets) == Kind::array && document.size(*sheets) == 1U,
            "an array member reads");
    if (sheets.has_value()) {
        const std::optional<ValueRef> sheet = document.first(*sheets);
        const std::optional<ValueRef> number =
            sheet.has_value() ? document.member(*sheet, "n") : std::optional<ValueRef>{};
        require(number.has_value() && document.number_text(*number) == std::optional<std::string_view>("-12.5e+3") &&
                    document.number(*number) == std::optional<double>(-12500.0) &&
                    !document.integer(*number).has_value(),
                "a number keeps its text and reads as a double, not as an integer");
    }
    const std::optional<ValueRef> flags = document.member(root, "flags");
    if (flags.has_value()) {
        const std::optional<ValueRef> first = document.first(*flags);
        const std::optional<ValueRef> second = first.has_value() ? document.next(*first) : std::optional<ValueRef>{};
        const std::optional<ValueRef> third = second.has_value() ? document.next(*second) : std::optional<ValueRef>{};
        require(first.has_value() && document.boolean(*first) == std::optional<bool>(true) && second.has_value() &&
                    document.boolean(*second) == std::optional<bool>(false) && third.has_value() &&
                    document.kind(*third) == Kind::null_value && !document.next(*third).has_value(),
                "literals read and the last element has no next");
    }
    require(!document.member(root, "missing").has_value(), "member is none for no member");
    std::vector<std::string_view> names{};
    for (std::optional<ValueRef> value = document.first(root); value.has_value(); value = document.next(*value)) {
        const std::optional<std::string_view> name = document.key(*value);
        if (name.has_value()) names.push_back(*name);
    }
    require(names.size() == 5U && names[0] == "format" && names[4] == "none", "members keep document order");
    require(!document.key(root).has_value(), "the root has no name");

    const ReadResult scalar = stx_json::read(" 0 ");
    require(scalar.succeeded() && (*scalar.document()).integer((*scalar.document()).root()) == std::optional<std::int64_t>(0),
            "a scalar document reads");
    const ReadResult escapes = stx_json::read("\"q\\\" b\\\\ s\\/ \\b\\f\\n\\r\\t \\u00e9 \\uD83D\\uDE00 caf\xC3\xA9\"");
    require(escapes.succeeded() &&
                (*escapes.document()).string((*escapes.document()).root()) ==
                    std::optional<std::string_view>("q\" b\\ s/ \b\f\n\r\t \xC3\xA9 \xF0\x9F\x98\x80 caf\xC3\xA9"),
            "escapes decode to UTF-8");
    const ReadResult nul = stx_json::read("\"a\\u0000b\"");
    require(nul.succeeded() &&
                (*nul.document()).string((*nul.document()).root()) == std::optional<std::string_view>(std::string_view("a\0b", 3U)),
            "an escaped U+0000 is accepted by default");

    const Document empty{};
    require(empty.node_count() == 1U && empty.kind(empty.root()) == Kind::null_value, "the empty document is null");
}

struct Refusal final {
    std::string_view text{};
    Error error{};
    std::size_t offset{};
};

void test_refusals() {
    const std::array<Refusal, 36> refusals{{
        {"", Error::unexpected_end, 0U},
        {"   ", Error::unexpected_end, 3U},
        {"\xEF\xBB\xBF{}", Error::byte_order_mark, 0U},
        {"{} x", Error::content_after_value, 3U},
        {"[1,]", Error::syntax_error, 3U},
        {"{\"a\":1,}", Error::syntax_error, 7U},
        {"{\"a\" 1}", Error::syntax_error, 5U},
        {"{a:1}", Error::syntax_error, 1U},
        {"[1 2]", Error::syntax_error, 3U},
        {"[1", Error::unexpected_end, 2U},
        {"{\"a\":", Error::unexpected_end, 5U},
        {"'a'", Error::syntax_error, 0U},
        {"tru", Error::invalid_literal, 0U},
        {"nul", Error::invalid_literal, 0U},
        {"True", Error::syntax_error, 0U},
        {"01", Error::content_after_value, 1U},
        {"-", Error::invalid_number, 1U},
        {"1.", Error::invalid_number, 2U},
        {".5", Error::syntax_error, 0U},
        {"1e", Error::invalid_number, 2U},
        {"+1", Error::syntax_error, 0U},
        {"\"a\\x\"", Error::invalid_escape, 2U},
        {"\"\\u12g4\"", Error::invalid_escape, 5U},
        {"\"\\uDE00\"", Error::invalid_unicode_escape, 1U},
        {"\"\\uD83D x\"", Error::invalid_unicode_escape, 1U},
        {"\"\\uD83D\\u0041\"", Error::invalid_unicode_escape, 1U},
        {std::string_view("\"a\0b\"", 5U), Error::nul_character, 2U},
        {"\"a\tb\"", Error::control_character, 2U},
        {"\"a\nb\"", Error::control_character, 2U},
        {"\"\xC3\x28\"", Error::invalid_utf8, 1U},
        {"\"\xED\xA0\x80\"", Error::invalid_utf8, 1U},
        {"\"\xC0\xAF\"", Error::invalid_utf8, 1U},
        {"{\"a\":1,\"a\":2}", Error::duplicate_name, 7U},
        {"\"abc", Error::unexpected_end, 4U},
        {"\"\\", Error::unexpected_end, 2U},
        {"[\xC3\xA9]", Error::syntax_error, 1U},
    }};
    for (const Refusal& entry : refusals) {
        for (int pass = 0; pass < 2; ++pass) {
            const Options options = pass == 0 ? Options{} : scalar_options();
            const ReadResult read = stx_json::read(entry.text, Limits{}, options);
            require(error_of(read) == entry.error && offset_of(read) == entry.offset,
                    std::string("refused as ") + std::string(stx_json::error_name(entry.error)) + " at " +
                        std::to_string(entry.offset) + ": " + std::string(entry.text) + " gave " +
                        std::string(stx_json::error_name(error_of(read))) + " at " +
                        std::to_string(offset_of(read)));
        }
    }
    Options refuse_nul{};
    refuse_nul.refuse_nul = true;
    const ReadResult nul = stx_json::read("\"\\u0000\"", Limits{}, refuse_nul);
    require(error_of(nul) == Error::nul_character && offset_of(nul) == 1U, "refuse_nul refuses an escaped U+0000");

    const ReadResult placed = stx_json::read("{\n  \"a\": 1,\r\n  \"\xC3\xA9\": tru }");
    const ReadFailure* const failure = placed.failure();
    require(failure != nullptr && (*failure).error == Error::invalid_literal && (*failure).position.line == 3U &&
                (*failure).position.column == 8U,
            "lines and columns count scalar values and each line ending once");
}

void test_limits() {
    Limits limits{};
    limits.input_bytes = 4U;
    require(error_of(stx_json::read("[1,2]", limits)) == Error::input_too_large && stx_json::read("[12]", limits).succeeded(),
            "the input bound");

    limits = Limits{};
    limits.depth = 3U;
    require(stx_json::read("[[1]]", limits).succeeded() && stx_json::read("[[[]]]", limits).succeeded(),
            "three levels read");
    require(error_of(stx_json::read("[[[1]]]", limits)) == Error::depth_exceeded &&
                error_of(stx_json::read("[[[[]]]]", limits)) == Error::depth_exceeded,
            "a fourth level is refused");
    const std::string deep(100000U, '[');
    require(error_of(stx_json::read(deep)) == Error::depth_exceeded, "a hostile nesting stops at the depth bound");

    limits = Limits{};
    limits.values = 3U;
    require(stx_json::read("[1,2]", limits).succeeded() &&
                error_of(stx_json::read("[1,2,3]", limits)) == Error::value_limit_exceeded &&
                stx_json::read("{\"a\":1,\"b\":2}", limits).succeeded(),
            "the value bound counts containers and scalars, not names");

    limits = Limits{};
    limits.members = 2U;
    require(stx_json::read("{\"a\":1,\"b\":2}", limits).succeeded() &&
                error_of(stx_json::read("[1,2,3]", limits)) == Error::member_limit_exceeded &&
                error_of(stx_json::read("{\"a\":1,\"b\":2,\"c\":3}", limits)) == Error::member_limit_exceeded,
            "the member bound");

    limits = Limits{};
    limits.string_bytes = 3U;
    require(stx_json::read("\"\\u00e9a\"", limits).succeeded() &&
                error_of(stx_json::read("\"\\u00e9ab\"", limits)) == Error::string_too_long &&
                error_of(stx_json::read("{\"abcd\":1}", limits)) == Error::string_too_long &&
                offset_of(stx_json::read("\"abcdef\"", limits)) == 4U,
            "the string bound counts decoded bytes, names included, and names the first byte past it");

    limits = Limits{};
    limits.number_bytes = 4U;
    require(stx_json::read("-1.5", limits).succeeded() &&
                error_of(stx_json::read("-1.25", limits)) == Error::number_too_long,
            "the number bound");

    limits = Limits{};
    limits.depth = stx_json::depth_ceiling + 1U;
    require(error_of(stx_json::read("1", limits)) == Error::invalid_limits, "a depth past the ceiling is refused");
    limits = Limits{};
    limits.values = 0U;
    require(error_of(stx_json::read("1", limits)) == Error::invalid_limits, "a zero bound is refused");

    limits = Limits{};
    limits.depth = stx_json::depth_ceiling;
    const std::string at_ceiling = std::string(stx_json::depth_ceiling - 1U, '[') + "1" +
                                   std::string(stx_json::depth_ceiling - 1U, ']');
    require(stx_json::read(at_ceiling, limits).succeeded(), "a document at the ceiling reads");
    const std::string past_ceiling = std::string(stx_json::depth_ceiling, '[') + "1" +
                                     std::string(stx_json::depth_ceiling, ']');
    require(error_of(stx_json::read(past_ceiling, limits)) == Error::depth_exceeded,
            "a document one level past the ceiling is refused");
}

// A string's decoded text, read with `options`; "<failed>" on failure.
std::string decoded(const std::string& json, const Options& options) {
    const ReadResult read = stx_json::read(json, Limits{}, options);
    if (!read.succeeded()) return "<failed>";
    const Document& document = *read.document();
    const std::optional<std::string_view> text = document.string(document.root());
    if (!text.has_value()) return "<not a string>";
    return std::string(*text);
}

// In-place decoding moves text down over every escape; the scan kernels
// step sixteen bytes at a time. Every escape kind and UTF-8 length, after
// every plain prefix of 0 to 40 bytes and before a plain tail, decodes the
// same under both kernel sets.
void test_in_place_decoding() {
    struct Piece final {
        std::string_view written{};
        std::string_view meaning{};
    };
    const std::array<Piece, 12> pieces{{
        {"\\n", "\n"},
        {"\\\"", "\""},
        {"\\\\", "\\"},
        {"\\/", "/"},
        {"\\u0041", "A"},
        {"\\u00e9", "\xC3\xA9"},
        {"\\u20AC", "\xE2\x82\xAC"},
        {"\\uD834\\uDD1E", "\xF0\x9D\x84\x9E"},
        {"\xC3\xA9", "\xC3\xA9"},
        {"\xE2\x82\xAC", "\xE2\x82\xAC"},
        {"\xF0\x9D\x84\x9E", "\xF0\x9D\x84\x9E"},
        {"\\t\\u00e9\xE2\x82\xAC\\\\", "\t\xC3\xA9\xE2\x82\xAC\\"},
    }};
    const std::string tail = "0123456789abcdefghij";
    for (std::size_t prefix = 0U; prefix <= 40U; ++prefix) {
        const std::string plain(prefix, 'x');
        for (const Piece& piece : pieces) {
            const std::string json = "\"" + plain + std::string(piece.written) + tail + std::string(piece.written) + "\"";
            const std::string expected = plain + std::string(piece.meaning) + tail + std::string(piece.meaning);
            const std::string selected = decoded(json, Options{});
            const std::string scalar = decoded(json, scalar_options());
            require(selected == expected && scalar == expected,
                    "in-place decoding after a prefix of " + std::to_string(prefix) + " bytes: " + json);
        }
    }
}

void test_repeated_names() {
    std::string large = "{";
    for (int index = 0; index < 40; ++index) {
        if (index != 0) large += ",";
        large += "\"k" + std::to_string(index) + "\":" + std::to_string(index);
    }
    std::string repeated = large + ",\"k7\":1,\"k3\":2}";
    large += "}";
    require(stx_json::read(large).succeeded(), "a large object of distinct names reads");
    const ReadResult refused = stx_json::read(repeated);
    // The earliest second occurrence in reading order is "k7".
    const std::size_t k7 = repeated.find("\"k7\":1");
    require(error_of(refused) == Error::duplicate_name && offset_of(refused) == k7,
            "a large object's repeated name is refused at its earliest second occurrence");
    const ReadResult escaped = stx_json::read("{\"a\":1,\"\\u0061\":2}");
    require(error_of(escaped) == Error::duplicate_name, "names are compared after decoding");
    Options keep{};
    keep.duplicates = Duplicates::keep;
    const ReadResult kept = stx_json::read("{\"a\":1,\"a\":2}", Limits{}, keep);
    require(kept.succeeded() && (*kept.document()).size((*kept.document()).root()) == 2U &&
                (*kept.document()).integer(*(*kept.document()).member((*kept.document()).root(), "a")) ==
                    std::optional<std::int64_t>(1),
            "keep keeps both, member finds the first");
    const ReadResult nested = stx_json::read("{\"a\":{\"a\":{\"a\":1}},\"b\":[{\"a\":1},{\"a\":2}]}");
    require(nested.succeeded(), "the same name in different objects is not repeated");
}

void test_tape() {
    const ReadResult read = stx_json::read("[[1,2],{\"x\":[]},3]");
    require(read.succeeded(), "a nested document reads");
    if (!read.succeeded()) return;
    const Document& document = *read.document();
    require(document.subtree_end(document.root()) == document.node_count(), "the root's subtree is the tape");
    const std::optional<ValueRef> inner = document.first(document.root());
    const std::optional<ValueRef> object = inner.has_value() ? document.next(*inner) : std::optional<ValueRef>{};
    const std::optional<ValueRef> last = object.has_value() ? document.next(*object) : std::optional<ValueRef>{};
    require(inner.has_value() && document.size(*inner) == 2U && object.has_value() &&
                document.kind(*object) == Kind::object && last.has_value() &&
                document.integer(*last) == std::optional<std::int64_t>(3),
            "next skips a whole subtree");
    if (object.has_value()) {
        const std::optional<ValueRef> empty = document.member(*object, "x");
        require(empty.has_value() && document.size(*empty) == 0U && !document.first(*empty).has_value() &&
                    document.subtree_end(*empty) == (*empty).index + 1U,
                "an empty container has no first child");
    }
}

void test_reader_steps() {
    const std::string_view text = "{\"a\":[1,2,3]}";
    stx_json::Reader reader{};
    std::vector<char> arena(stx_json::Reader::arena_bytes(text));
    require(reader.prepare(text, Limits{}, Options{}, arena).error == Error::none, "prepare succeeds");
    const std::size_t bytes = reader.node_block_bytes();
    require(bytes != 0U && bytes % stx_json::block_alignment == 0U, "the node block's size is whole blocks");
    std::unique_ptr<stx_json::detail::Chunk[]> block(new stx_json::detail::Chunk[bytes / 16U]);
    Document document{};
    const std::span<std::byte> too_small(reinterpret_cast<std::byte*>(block.get()), bytes - 16U);
    require(reader.read(too_small, document).error == Error::block_too_small, "a small block is refused");
    stx_json::Reader second{};
    require(second.prepare(text, Limits{}, Options{}, arena).error == Error::none, "a second reader prepares");
    const std::span<std::byte> whole(reinterpret_cast<std::byte*>(block.get()), bytes);
    require(second.read(whole, document).error == Error::none && document.size(document.root()) == 1U,
            "a read over caller blocks");
    require(second.read(whole, document).error == Error::misuse, "a second read is misuse");
    require(document.bytes_held() == text.size() + bytes, "bytes_held counts both blocks");
    require(stx_json::read_bytes_bound(text.size(), Limits{}) >= text.size() + bytes,
            "read_bytes_bound covers the blocks this input asked for");
}

// Inputs whose structural bytes or sizes press the node bound: none may
// reach Error::internal, and each agrees between the kernel sets.
void test_node_bound() {
    std::vector<std::string> inputs{};
    inputs.push_back(std::string(5000U, ','));
    inputs.push_back("[" + std::string(5000U, ','));
    inputs.push_back(std::string(1000U, '[') + std::string(1000U, ']'));
    std::string zeros = "[";
    for (int index = 0; index < 4000; ++index) zeros += index == 0 ? "0" : ",0";
    inputs.push_back(zeros + "]");
    inputs.push_back(zeros);
    std::string names = "{";
    for (int index = 0; index < 3000; ++index) names += (index == 0 ? "\"" : ",\"") + std::to_string(index) + "\":0";
    inputs.push_back(names + "}");
    inputs.push_back(names + ",\"0\":0}");
    inputs.push_back("[\"" + std::string(4000U, ',') + "\"]");
    inputs.push_back(std::string(512U, '[') + std::string(4000U, ':'));
    for (const std::string& input : inputs) {
        const ReadResult selected = stx_json::read(input);
        const ReadResult scalar = stx_json::read(input, Limits{}, scalar_options());
        require(error_of(selected) != Error::internal && error_of(selected) == error_of(scalar) &&
                    offset_of(selected) == offset_of(scalar),
                "a structure-heavy input stays inside the node bound: " + input.substr(0U, 24U));
    }
}

} // namespace

int main() {
    test_documents();
    test_refusals();
    test_limits();
    test_in_place_decoding();
    test_repeated_names();
    test_tape();
    test_reader_steps();
    test_node_bound();
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "stx_json reader tests passed\n";
    return 0;
}
