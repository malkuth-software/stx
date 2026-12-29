// stx_zlib deflate contract fuzzer: settings and input split from the fuzz
// bytes; the stream is encoded with a fuzz-chosen buffer schedule and must
// be byte-identical to a whole-buffer encode, and inflate must restore the
// input exactly. Any contract break aborts.
//
// Ported from gui_forms_tests fuzz/deflate_fuzz.cpp, a fuzzer of stx_zlib
// alone (owner ruling 2026-12-28); the downstream file stays. With
// STX_ZLIB_FUZZ_STANDALONE it runs a deterministic smoke set in the normal
// suite, after a negative control showing the schedule comparison and the
// round-trip comparison report a difference.
#include "stx_zlib/deflate.hpp"
#include "stx_zlib/inflate.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>
#include <vector>

namespace {
using namespace stx_zlib;
constexpr std::size_t input_limit = 16384;

struct Workspace final {
    std::unique_ptr<DeflateStream> deflate = std::make_unique<DeflateStream>();
    std::unique_ptr<InflateStream> inflate = std::make_unique<InflateStream>();
    std::vector<std::byte> whole = std::vector<std::byte>(input_limit * 2U + 4096U);
    std::vector<std::byte> split = std::vector<std::byte>(input_limit * 2U + 4096U);
    std::vector<std::byte> restored = std::vector<std::byte>(input_limit);
};

// Encodes input with at most `step` input and output bytes per call (0 means
// whole buffers), flushing with none until the final input extent; returns
// the produced length or aborts on a broken contract.
std::size_t encode(DeflateStream& stream, const DeflateOptions& options, std::span<const std::byte> input,
                   std::span<std::byte> output, std::size_t step) {
    if (stream.reset(options) != DeflateError::none) std::abort();
    std::size_t consumed = 0;
    std::size_t produced = 0;
    // Each call either moves a byte or acknowledges a boundary; the bound is
    // generous and finite.
    const std::size_t bound = (input.size() + output.size()) * 4U + 4096U;
    for (std::size_t call = 0; call < bound; ++call) {
        std::size_t take = input.size() - consumed;
        std::size_t room = output.size() - produced;
        if (step != 0U) {
            take = std::min(take, step);
            room = std::min(room, step);
        }
        const std::span<const std::byte> source = input.subspan(consumed, take);
        const std::span<std::byte> destination = output.subspan(produced, room);
        // finish only with the final input extent: finish closes the stream
        // after the input it is given.
        const bool final_extent = consumed + take == input.size();
        const DeflateFlush flush = final_extent ? DeflateFlush::finish : DeflateFlush::none;
        const DeflateResult result = stream.process(source, destination, flush);
        if (result.input_consumed > take || result.output_produced > room) std::abort();
        if (result.status == DeflateStatus::error) std::abort();
        consumed += result.input_consumed;
        produced += result.output_produced;
        if (result.status == DeflateStatus::stream_end) {
            if (consumed != input.size()) std::abort();
            return produced;
        }
    }
    std::abort();
}

// The schedule property: the same bytes whatever the buffer schedule.
bool same_encoding(std::span<const std::byte> first, std::span<const std::byte> second) {
    const bool result = first.size() == second.size() && std::equal(first.begin(), first.end(), second.begin());
    return result;
}

// The round-trip property: inflate restores exactly the payload.
bool restores(InflateStream& inflate, const DeflateOptions& options, std::span<const std::byte> encoded,
              std::span<const std::byte> payload, std::span<std::byte> restored) {
    InflateOptions settings{};
    settings.format = options.format == DeflateFormat::zlib ? InflateFormat::zlib : InflateFormat::raw_deflate;
    settings.window_bits = 15U;
    settings.limits.input_bytes.value = encoded.size();
    settings.limits.output_bytes.value = payload.size();
    settings.limits.work.value = 1ULL << 40U;
    if (inflate.reset(settings) != InflateError::none) return false;
    const std::span<std::byte> space = restored.first(payload.size());
    const InflateResult result = inflate.process(encoded, space, true);
    const bool complete = result.status == InflateStatus::stream_end && result.output_produced == payload.size();
    const bool result_same = complete && std::equal(payload.begin(), payload.end(), space.begin());
    return result_same;
}

Workspace& workspace() {
    static Workspace work{};
    return work;
}

DeflateOptions options_from(std::uint8_t settings, std::uint8_t strategy_byte, std::size_t payload_bytes,
                            std::size_t output_bytes) {
    DeflateOptions options{};
    options.format = (settings & 0x80U) != 0U ? DeflateFormat::raw_deflate : DeflateFormat::zlib;
    options.level = static_cast<int>(settings % 10U);
    const std::array<DeflateStrategy, 5> strategies{DeflateStrategy::normal, DeflateStrategy::filtered,
        DeflateStrategy::huffman_only, DeflateStrategy::rle, DeflateStrategy::fixed};
    options.strategy = strategies[strategy_byte % strategies.size()];
    options.window_bits = 9U + (static_cast<std::uint32_t>(strategy_byte) >> 4U) % 7U;
    options.memory_level = 1U + (static_cast<std::uint32_t>(strategy_byte) >> 1U) % 9U;
    options.input_limit.value = payload_bytes;
    options.output_limit.value = output_bytes;
    options.work_limit.value = 1ULL << 40U;
    return options;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 4U) return 0;
    Workspace& work = workspace();
    const std::size_t step = data[2] % 9U;
    const std::span<const std::byte> payload =
        std::as_bytes(std::span<const std::uint8_t>(data + 3U, std::min(size - 3U, input_limit)));
    const DeflateOptions options = options_from(data[0], data[1], payload.size(), work.whole.size());
    const std::size_t whole = encode(*work.deflate, options, payload, work.whole, 0U);
    const std::size_t split = encode(*work.deflate, options, payload, work.split, step);
    const std::span<const std::byte> whole_bytes(work.whole.data(), whole);
    const std::span<const std::byte> split_bytes(work.split.data(), split);
    if (!same_encoding(whole_bytes, split_bytes)) std::abort();
    if (!restores(*work.inflate, options, whole_bytes, payload, work.restored)) std::abort();
    return 0;
}

#if defined(STX_ZLIB_FUZZ_STANDALONE)
int main() {
    std::vector<std::uint8_t> input(300);
    for (std::size_t index = 0; index < input.size(); ++index) input[index] = static_cast<std::uint8_t>(index * 7U);
    // Negative controls: two different encodings of one payload differ, and
    // a payload changed after encoding is not restored.
    Workspace& work = workspace();
    const std::span<const std::byte> payload = std::as_bytes(std::span<const std::uint8_t>(input));
    const DeflateOptions stored = options_from(0U, 0U, payload.size(), work.whole.size());
    const DeflateOptions packed = options_from(9U, 0U, payload.size(), work.split.size());
    const std::size_t stored_bytes = encode(*work.deflate, stored, payload, work.whole, 0U);
    const std::size_t packed_bytes = encode(*work.deflate, packed, payload, work.split, 0U);
    const std::span<const std::byte> stored_span(work.whole.data(), stored_bytes);
    if (same_encoding(stored_span, std::span<const std::byte>(work.split.data(), packed_bytes))) return 1;
    if (!restores(*work.inflate, stored, stored_span, payload, work.restored)) return 1;
    std::vector<std::uint8_t> changed = input;
    changed[150] ^= 1U;
    const std::span<const std::byte> other = std::as_bytes(std::span<const std::uint8_t>(changed));
    if (restores(*work.inflate, stored, stored_span, other, work.restored)) return 1;
    // The smoke set: every level, both formats, every strategy, schedules 0..8.
    for (std::uint32_t settings = 0; settings < 180U; ++settings) {
        input[0] = static_cast<std::uint8_t>(settings * 13U);
        input[1] = static_cast<std::uint8_t>(settings * 29U);
        input[2] = static_cast<std::uint8_t>(settings);
        static_cast<void>(LLVMFuzzerTestOneInput(input.data(), input.size()));
    }
    return 0;
}
#endif
