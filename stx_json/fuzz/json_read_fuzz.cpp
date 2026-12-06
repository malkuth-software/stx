// stx_json under libFuzzer, in the pattern of stxlib_xml_fuzz. Each input is
// read four ways: with the selected and the scalar kernels, each refusing
// and keeping repeated names. Then:
// - the two kernel sets must agree exactly: the same failure at the same
//   position, or the same tape (every node's kind, flags, links and text);
// - a refused read must name a position inside the input;
// - an accepted document must write (Writer::copy), the text must read
//   back to the same tape shape and texts, and writing that must give the
//   same bytes;
// - every number must answer number() without fault, and an integer()
//   within 2^53 must equal its number().
// Any broken promise traps.
//
// Build: STX_JSON_FUZZ=ON with Clang (-fsanitize=fuzzer); see CMakeLists.txt.
// With STX_JSON_FUZZ_STANDALONE the same entry runs from a main of its own
// over seeded mutations of a small corpus, for a toolchain without
// libFuzzer (ctest stx_json_read_fuzz_tests).
// Run: stx_json_fuzz corpus/ -max_len=65536.

#include "stx_json/json.hpp"
#include "stx_json/writer.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#if defined(STX_JSON_FUZZ_STANDALONE)
#include <array>
#endif

namespace {

using stx_json::Document;
using stx_json::Duplicates;
using stx_json::Limits;
using stx_json::Options;
using stx_json::ReadResult;
using stx_json::Scan;
using stx_json::ValueRef;
using stx_json::detail::Node;

void require(const bool condition) {
    if (!condition) std::abort();
}

bool same_tape(const Document& left, const Document& right) {
    const std::span<const Node> left_nodes = left.nodes();
    const std::span<const Node> right_nodes = right.nodes();
    if (left_nodes.size() != right_nodes.size()) return false;
    for (std::size_t index = 0U; index < left_nodes.size(); ++index) {
        const Node& a = left_nodes[index];
        const Node& b = right_nodes[index];
        if (a.kind != b.kind || a.flags != b.flags || a.next != b.next) return false;
        if (left.node_text(a) != right.node_text(b)) return false;
        const bool container = a.kind == stx_json::detail::NodeKind::array || a.kind == stx_json::detail::NodeKind::object;
        if (container && (a.offset != b.offset || a.bytes != b.bytes)) return false;
    }
    return true;
}

bool same_outcome(const ReadResult& left, const ReadResult& right) {
    if (left.succeeded() != right.succeeded()) return false;
    if (!left.succeeded()) {
        const stx_json::ReadFailure& a = *left.failure();
        const stx_json::ReadFailure& b = *right.failure();
        return a.error == b.error && a.position.byte_offset == b.position.byte_offset &&
               a.position.line == b.position.line && a.position.column == b.position.column;
    }
    return same_tape(*left.document(), *right.document());
}

std::string written(const Document& document) {
    std::string text{};
    stx_json::Writer writer(text);
    writer.copy(document, document.root());
    require(writer.error() == stx_json::WriteError::none);
    return text;
}

void check_numbers(const Document& document) {
    const std::span<const Node> nodes = document.nodes();
    for (std::size_t index = 0U; index < nodes.size(); ++index) {
        if (nodes[index].kind != stx_json::detail::NodeKind::number) continue;
        const ValueRef value{static_cast<std::uint32_t>(index)};
        const std::optional<double> real = document.number(value);
        const std::optional<std::int64_t> whole = document.integer(value);
        if (whole.has_value() && *whole >= -(std::int64_t{1} << 53) && *whole <= (std::int64_t{1} << 53)) {
            require(real.has_value() && *real == static_cast<double>(*whole));
        }
    }
}

void check(const std::string_view input, const Duplicates duplicates) {
    Limits limits{};
    limits.input_bytes = static_cast<std::size_t>(1) * 1024 * 1024;
    Options selected{};
    selected.duplicates = duplicates;
    Options scalar = selected;
    scalar.scan = Scan::scalar;
    const ReadResult fast = stx_json::read(input, limits, selected);
    const ReadResult reference = stx_json::read(input, limits, scalar);
    require(same_outcome(fast, reference));
    if (!fast.succeeded()) {
        require((*fast.failure()).position.byte_offset <= input.size());
        require((*fast.failure()).error != stx_json::Error::internal);
        return;
    }
    const Document& document = *fast.document();
    check_numbers(document);
    const std::string text = written(document);
    const ReadResult again = stx_json::read(text, limits, selected);
    require(again.succeeded());
    require(same_tape(document, *again.document()));
    require(written(*again.document()) == text);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const char* const bytes = size == 0U ? "" : reinterpret_cast<const char*>(data);
    const std::string_view input(bytes, size);
    check(input, Duplicates::refuse);
    check(input, Duplicates::keep);
    return 0;
}

#if defined(STX_JSON_FUZZ_STANDALONE)
namespace {

// One xorshift64 step: advances `state` and returns it.
std::uint64_t next_random(std::uint64_t& state) {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    return state;
}

} // namespace

int main() {
    const std::array<std::string_view, 8> seeds{{
        "{\"a\":[1,2.5e-3,true,false,null],\"b\":{\"c\":\"d\\u00e9\\n\"}}",
        "[\"\\uD834\\uDD1E\",\"caf\xC3\xA9\",-0,1e400,123456789012345678901234567890]",
        "{\"k0\":0,\"k1\":1,\"k2\":2,\"k3\":3,\"k4\":4,\"k5\":5,\"k6\":6,\"k7\":7,\"k8\":8,\"k9\":9}",
        "[[[[[[[[[[]]]]]]]]]]",
        "\"0123456789abcdef0123456789abcdef\\\"\\\\\\/\\b\\f\\n\\r\\t\"",
        "{\"\":{\"\":{\"\":[]}}}",
        "  [ 1 , { \"x\" : [ ] } ]  ",
        "[0.1,1E+2,-1e-2,0e0,9007199254740993]",
    }};
    std::uint64_t state = 0x243F6A8885A308D3U;
    for (const std::string_view seed : seeds) {
        LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(seed.data()), seed.size());
        for (int round = 0; round < 4000; ++round) {
            std::string mutated(seed);
            const std::uint64_t edits = 1U + next_random(state) % 4U;
            for (std::uint64_t edit = 0U; edit < edits; ++edit) {
                const std::uint64_t choice = next_random(state);
                const std::size_t at = mutated.empty() ? 0U : static_cast<std::size_t>(choice % mutated.size());
                switch ((choice >> 32U) % 4U) {
                case 0U:
                    if (!mutated.empty()) mutated[at] = static_cast<char>(next_random(state) & 0xFFU);
                    break;
                case 1U:
                    if (!mutated.empty()) mutated.erase(at, 1U);
                    break;
                case 2U: {
                    const char structural[] = "[]{}\":,\\0eE.-+ \x80\xC3";
                    mutated.insert(at, 1U, structural[next_random(state) % (sizeof(structural) - 1U)]);
                    break;
                }
                default:
                    if (!mutated.empty()) mutated.insert(at, mutated.substr(at, 1U + next_random(state) % 8U));
                    break;
                }
            }
            LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(mutated.data()), mutated.size());
        }
    }
    return 0;
}
#endif
