// Reader and read() (json.hpp): the standard-typed steps over STXlib's one
// JSON reader core (stxlib/json_tape.hpp). The state machine, the kernels
// and the node bound are the core's; this file converts the limits and
// failures, picks the kernels by STXlib's SIMD level, and gives read() its
// blocks from new.

#include "stx_json/json.hpp"

#include "stxlib/simd.hpp"

#include <new>

namespace stx_json {

namespace {

[[nodiscard]] stxlib::JsonLimits core_limits(const Limits& limits) noexcept {
    stxlib::JsonLimits converted{};
    converted.input_bytes = limits.input_bytes;
    converted.depth = limits.depth;
    converted.values = limits.values;
    converted.members = limits.members;
    converted.string_bytes = limits.string_bytes;
    converted.number_bytes = limits.number_bytes;
    return converted;
}

[[nodiscard]] stxlib::JsonOptions core_options(const Options& options) noexcept {
    stxlib::JsonOptions converted{};
    converted.duplicates = options.duplicates;
    converted.refuse_nul = options.refuse_nul;
    converted.scan = options.scan;
    return converted;
}

[[nodiscard]] ReadFailure failure_of(const stxlib::JsonFailure& failure) noexcept {
    ReadFailure converted{};
    converted.error = failure.error;
    converted.position.byte_offset = failure.position.byte_offset;
    converted.position.line = failure.position.line;
    converted.position.column = failure.position.column;
    return converted;
}

[[nodiscard]] ReadFailure failure_at(const Error error) noexcept {
    ReadFailure failure{};
    failure.error = error;
    return failure;
}

[[nodiscard]] bool use_vector_scan(const Options& options) noexcept {
    if (options.scan == Scan::scalar) return false;
    const bool vector = stxlib::simd::selected_level() >= stxlib::simd::Level::vector128;
    return vector;
}

} // namespace

std::size_t read_bytes_bound(const std::size_t input_bytes, const Limits& limits) noexcept {
    const std::size_t bound = stxlib::json_read_bytes_bound(input_bytes, core_limits(limits));
    return bound;
}

ReadFailure Reader::prepare(const std::string_view text, const Limits& limits, const Options& options,
                            const std::span<char> arena) noexcept {
    input_bytes_ = text.size();
    const stxlib::JsonFailure prepared = core_.prepare(text.data(), text.size(), core_limits(limits),
                                                       core_options(options), use_vector_scan(options), arena.data(),
                                                       arena.size());
    return failure_of(prepared);
}

ReadFailure Reader::read(const std::span<std::byte> node_block, Document& document) noexcept {
    stxlib::JsonTape tape{};
    const stxlib::JsonFailure read_failure = core_.read(node_block.data(), node_block.size(), tape);
    if (read_failure.error != Error::none) return failure_of(read_failure);
    Document read_document{};
    read_document.nodes_ = std::span<const detail::Node>(tape.nodes, tape.count);
    // An empty input's arena may be null; it never reads (unexpected_end),
    // so a tape always has one, but the empty document's arena stays then.
    if (tape.arena != nullptr) read_document.arena_ = tape.arena;
    read_document.bytes_held_ = input_bytes_ + core_.node_block_bytes();
    document = std::move(read_document);
    return ReadFailure{};
}

ReadResult read(const std::string_view text, const Limits& limits, const Options& options) noexcept {
    Reader reader{};
    // At least one byte, so an empty input still has an arena to point at.
    const std::size_t arena_bytes = text.empty() ? 1U : text.size();
    std::unique_ptr<char[]> arena(new (std::nothrow) char[arena_bytes]);
    if (!arena) return ReadResult::from_failure(failure_at(Error::out_of_memory));
    const ReadFailure prepared = reader.prepare(text, limits, options, std::span<char>(arena.get(), arena_bytes));
    if (prepared.error != Error::none) return ReadResult::from_failure(prepared);
    const std::size_t chunks = reader.node_block_bytes() / block_alignment;
    std::unique_ptr<detail::Chunk[]> block(new (std::nothrow) detail::Chunk[chunks == 0U ? 1U : chunks]);
    if (!block) return ReadResult::from_failure(failure_at(Error::out_of_memory));
    Document document{};
    const std::span<std::byte> node_block(reinterpret_cast<std::byte*>(block.get()), chunks * block_alignment);
    const ReadFailure read_failure = reader.read(node_block, document);
    if (read_failure.error != Error::none) return ReadResult::from_failure(read_failure);
    document.owned_arena_ = std::move(arena);
    document.owned_nodes_ = std::move(block);
    return ReadResult::from_document(std::move(document));
}

} // namespace stx_json
