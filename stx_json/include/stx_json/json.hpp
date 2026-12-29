#pragma once

// stx_json: JSON (RFC 8259) in standard C++ types, over STXlib's one JSON
// reader core (stxlib/json_tape.hpp, beside stxlib::xml; the owner,
// 2026-12-05: the core in STXlib, this package its standard-typed public
// face, as with conv). A writer is beside it (writer.hpp). Public types are
// standard C++ types; the enumerations Error, Duplicates and Scan are the
// core's own (plain enumerations, re-exported by name), and the tape's node
// is the core's 16-byte aggregate. Design and proofs: STXlib's
// src/algorithms/json/DESIGN.md.
//
// The document is a flat value tape. Every value, and every member's name,
// is one 16-byte node in one array, in document order of its start (a
// container before its contents). An array's elements, and an object's
// members, are linked by index; a member's name is the node just before
// its value. Strings are decoded into the document's arena (the input's
// size), each string's text and each number's text at its own offset, so a
// document holds the input's bytes once and one node per value, whatever
// its shape. Neither reading, querying, walking,
// writing (Writer::copy) nor destroying a document recurses.
//
// How a read runs (Reader, in two steps over two caller blocks, or read()
// with allocated ones):
//   1. prepare(): checks the limits, the input's size and the byte order
//      mark, and sizes the node block from the input's size alone: the node
//      bound caps the nodes any parse of n bytes can write, valid or not
//      (STXlib's DESIGN.md, "The node bound"). The arena block is the
//      input's size (arena_bytes()). Nothing is read yet.
//   2. node_block_bytes(), then read(): one pass of a flat state machine
//      over the input, with an explicit stack of at most Limits::depth
//      frames, writing nodes, decoding strings into the arena and checking
//      every rule and limit as it goes. The input must stay unchanged until
//      read() returns.
// The string scanner and the whitespace skip have a scalar reference and a
// 128-bit vector forms (portable, SSE2, NEON and Wasm SIMD128). Hosted
// reads select by the process-wide SIMD level and path. The fuzz targets
// compare documents against the scalar reference. The
// state machine, the kernels and the number reader are the core's; this
// package adds the standard-typed queries and read(), whose two blocks come
// from a BlockSource: STXlib's allocator by default, or the caller's (the
// bounded-memory test counts them through one).
//
// The rules, beyond RFC 8259's grammar:
// - the input is UTF-8; a byte order mark is refused (byte_order_mark), as
//   are UTF-16 and UTF-32 (they fail as syntax or UTF-8 errors). Strings
//   must be well-formed UTF-8 (no overlong form, no encoded surrogate,
//   nothing above U+10FFFF); outside strings only ASCII may appear;
// - an escaped surrogate must be a high one followed at once by an escaped
//   low one; a lone or reversed surrogate is invalid_unicode_escape;
// - a raw byte below 0x20 in a string is refused (control_character, or
//   nul_character for 0x00); an escaped U+0000 is accepted unless
//   Options::refuse_nul;
// - an object naming one member twice is refused (duplicate_name) unless
//   Options::duplicates is keep, which keeps both in document order;
//   member() then finds the first;
// - numbers are checked against the grammar only and keep their text.
//   integer() and unsigned_integer() read an integer written without
//   fraction or exponent exactly, or say none when it does not fit;
//   number() gives the correctly rounded double (subnormals included), or
//   none when its magnitude rounds past the largest double.
// Each limit in Limits, exceeded, gives its own Error and where it was met.
//
// Failure. A read returns its Document or a ReadFailure: the Error and its
// SourcePosition. Nothing throws: an allocation read() needs and cannot
// get is Error::out_of_memory. When two problems are in one input, the one
// met first in reading order is reported, except that a repeated name in an
// object of more than eight members is found when that object closes.
//
// Identity of values: a ValueRef is an index into its own document, valid
// for that document while it lives. A ref out of a document's range ends
// the process (a programmer error, never input).

#include "stxlib/json_tape.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

namespace stx_json {

// The core's refusals (stxlib/json_tape.hpp lists them): none,
// invalid_limits, input_too_large, byte_order_mark, invalid_utf8,
// unexpected_end, syntax_error, invalid_literal, invalid_number,
// number_too_long, invalid_escape, invalid_unicode_escape,
// control_character, nul_character, string_too_long, depth_exceeded,
// value_limit_exceeded, member_limit_exceeded, duplicate_name,
// content_after_value, out_of_memory, block_too_small, misuse, internal.
using Error = stxlib::JsonError;

// A stable lower-case name ("duplicate_name"), for messages; "unknown" for a
// value outside the set.
[[nodiscard]] std::string_view error_name(Error error) noexcept;

// Every bound a read enforces. Each one, exceeded, gives its own Error.
struct Limits final {
    std::size_t input_bytes{static_cast<std::size_t>(64) * 1024 * 1024};
    // The outermost value is at depth 1; a scalar inside one array is at
    // depth 2. At most depth_ceiling.
    std::uint32_t depth{512U};
    // Values in the document, containers included, names not.
    std::uint32_t values{1U << 24U};
    // Elements of one array, or members of one object.
    std::uint32_t members{1U << 24U};
    // One string or member name, in bytes once decoded.
    std::size_t string_bytes{static_cast<std::size_t>(16) * 1024 * 1024};
    // One number's text.
    std::size_t number_bytes{4096U};
};

// The largest Limits::depth accepted: the reader keeps one 16-byte frame
// per open container in its node block, never on the call stack.
inline constexpr std::uint32_t depth_ceiling = stxlib::json_depth_ceiling;

// refuse: a repeated name is duplicate_name (RFC 8259 section 4: names
// SHOULD be unique; a repeated name has no agreed meaning). keep: both
// members are kept, in document order.
using Duplicates = stxlib::JsonDuplicates;

// selected: the kernels of the process's SIMD level (stxlib::simd).
// scalar: the scalar reference kernels, for differential tests and
// benchmarks.
using Scan = stxlib::JsonScan;

struct Options final {
    Duplicates duplicates{Duplicates::refuse};
    // Refuses an escaped U+0000 (nul_character), for consumers that pass
    // strings to C APIs.
    bool refuse_nul{false};
    Scan scan{Scan::selected};
};

// Where a problem was found. Lines and columns count from 1; a column
// counts Unicode scalar values from the start of its line (an ill-formed
// byte counts as one); CR LF, CR and LF each end one line. byte_offset
// counts bytes from the start of the input.
struct SourcePosition final {
    std::size_t byte_offset{0U};
    std::uint32_t line{0U};
    std::uint32_t column{0U};
};

struct ReadFailure final {
    Error error{Error::none};
    SourcePosition position{};
};

enum class Kind : std::uint8_t {
    null_value = 0,
    boolean = 1,
    number = 2,
    string = 3,
    array = 4,
    object = 5,
};

// "null", "boolean", "number", "string", "array" or "object"; "unknown"
// outside the set.
[[nodiscard]] std::string_view kind_name(Kind kind) noexcept;

// A value of a Document: an index, typed so it is not confused with a
// count or a byte offset.
struct ValueRef final {
    std::uint32_t index{0U};

    [[nodiscard]] constexpr bool operator==(const ValueRef other) const noexcept { return index == other.index; }
    [[nodiscard]] constexpr bool operator!=(const ValueRef other) const noexcept { return index != other.index; }
};

namespace detail {

// The core's tape (stxlib/json_tape.hpp): what a node is, its flags, and the
// 16-byte node. A member's name is a name node, never handed out as a value.
using NodeKind = stxlib::detail::JsonNodeKind;
using Node = stxlib::detail::JsonNode;
inline constexpr std::uint8_t node_member = stxlib::detail::json_node_member;
inline constexpr std::uint8_t node_integral = stxlib::detail::json_node_integral;
inline constexpr std::uint8_t node_negative = stxlib::detail::json_node_negative;

struct alignas(16) Chunk final {
    std::byte bytes[16];
};

} // namespace detail

// Where read() takes the two blocks a document then owns: the arena and the
// node block. take() gives a block of `bytes` aligned to block_alignment
// (16), or null when it cannot, and the read then fails with out_of_memory;
// give() takes back a block take() gave, with the same byte count. A source
// must outlive every document read from it. read() without a source takes
// the blocks from STXlib's allocator (stxlib::memory).
class BlockSource {
public:
    [[nodiscard]] virtual void* take(std::size_t bytes) noexcept = 0;
    virtual void give(void* block, std::size_t bytes) noexcept = 0;

protected:
    BlockSource() noexcept = default;
    BlockSource(const BlockSource&) noexcept = default;
    BlockSource& operator=(const BlockSource&) noexcept = default;
    ~BlockSource() = default;
};

namespace detail {

// A block from a BlockSource, given back to it when this ends or is
// assigned over.
class OwnedBlock final {
public:
    OwnedBlock() noexcept = default;
    OwnedBlock(BlockSource& source, void* block, std::size_t bytes) noexcept
        : source_(&source), block_(block), bytes_(bytes) {}
    OwnedBlock(OwnedBlock&& other) noexcept;
    OwnedBlock& operator=(OwnedBlock&& other) noexcept;
    OwnedBlock(const OwnedBlock&) = delete;
    OwnedBlock& operator=(const OwnedBlock&) = delete;
    ~OwnedBlock() { give_back(); }

    [[nodiscard]] void* get() const noexcept { return block_; }

private:
    void give_back() noexcept;

    BlockSource* source_{nullptr};
    void* block_{nullptr};
    std::size_t bytes_{0U};
};

} // namespace detail

class Reader;
class ReadResult;

// Both steps of a Reader with blocks from `blocks`, which the document then
// owns (defined in reader.cpp; declared here so Document can befriend it).
[[nodiscard]] ReadResult read(std::string_view text, BlockSource& blocks, const Limits& limits = Limits{},
                              const Options& options = Options{}) noexcept;
// The same with the blocks from STXlib's allocator.
[[nodiscard]] ReadResult read(std::string_view text, const Limits& limits = Limits{},
                              const Options& options = Options{}) noexcept;

class Document final {
public:
    // The empty document: one null root.
    Document() noexcept;
    Document(Document&& other) noexcept;
    Document& operator=(Document&& other) noexcept;
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;
    ~Document() = default;

    [[nodiscard]] ValueRef root() const noexcept { return ValueRef{}; }
    // Nodes held: values and member names.
    [[nodiscard]] std::size_t node_count() const noexcept { return nodes_.size(); }
    // The bytes the document's storage holds (arena and node block), for
    // memory accounting.
    [[nodiscard]] std::size_t bytes_held() const noexcept { return bytes_held_; }

    [[nodiscard]] Kind kind(ValueRef value) const noexcept;
    [[nodiscard]] bool is(ValueRef value, Kind expected) const noexcept;

    [[nodiscard]] std::optional<bool> boolean(ValueRef value) const noexcept;
    // A string's decoded UTF-8, borrowed from this document (valid while it
    // lives and is not moved from or assigned to).
    [[nodiscard]] std::optional<std::string_view> string(ValueRef value) const& noexcept;
    std::optional<std::string_view> string(ValueRef value) const&& = delete;
    // A number's text as written ("-1.50e3"), borrowed as string().
    [[nodiscard]] std::optional<std::string_view> number_text(ValueRef value) const& noexcept;
    std::optional<std::string_view> number_text(ValueRef value) const&& = delete;
    // A number written without fraction or exponent, when it fits; else
    // none (also for "1.0" and "1e2", which are not written as integers).
    [[nodiscard]] std::optional<std::int64_t> integer(ValueRef value) const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> unsigned_integer(ValueRef value) const noexcept;
    // Any number as the correctly rounded double (round to nearest, ties to
    // even; subnormals and signed zero kept); none when not a number, or
    // when the magnitude rounds past the largest finite double.
    [[nodiscard]] std::optional<double> number(ValueRef value) const noexcept;

    // Elements of an array or members of an object; 0 for other kinds.
    [[nodiscard]] std::size_t size(ValueRef value) const noexcept;
    // The first element or member value; none when empty or not a container.
    [[nodiscard]] std::optional<ValueRef> first(ValueRef container) const noexcept;
    // The next element or member value of the same container; none after
    // the last and for the root.
    [[nodiscard]] std::optional<ValueRef> next(ValueRef child) const noexcept;
    // The value of the first member named `name` (compared after decoding),
    // or none (also when `object` is not an object). Linear in the members.
    [[nodiscard]] std::optional<ValueRef> member(ValueRef object, std::string_view name) const noexcept;
    // The name of a member value, borrowed as string(); none for a value
    // that is not a member.
    [[nodiscard]] std::optional<std::string_view> key(ValueRef value) const& noexcept;
    std::optional<std::string_view> key(ValueRef value) const&& = delete;
    // One past the last node of `value`'s subtree: the nodes [value, end)
    // are the value and everything inside it, in document order.
    [[nodiscard]] std::uint32_t subtree_end(ValueRef value) const noexcept;

    // The tape itself, for walkers that read it in order (Writer::copy).
    [[nodiscard]] std::span<const detail::Node> nodes() const& noexcept { return nodes_; }
    std::span<const detail::Node> nodes() const&& = delete;
    [[nodiscard]] std::string_view node_text(const detail::Node& node) const& noexcept;
    std::string_view node_text(const detail::Node& node) const&& = delete;

private:
    friend class Reader;
    friend class ReadResult;
    friend ReadResult read(std::string_view text, BlockSource& blocks, const Limits& limits,
                           const Options& options) noexcept;

    [[nodiscard]] const detail::Node& node(ValueRef value) const noexcept;

    std::span<const detail::Node> nodes_;
    const char* arena_{nullptr};
    std::size_t bytes_held_{0U};
    // Set when the document owns its blocks (read()); empty when it borrows
    // a Reader's caller blocks.
    detail::OwnedBlock owned_arena_{};
    detail::OwnedBlock owned_nodes_{};
};

// A read's outcome: its document, or why it failed. Never both.
class ReadResult final {
public:
    [[nodiscard]] static ReadResult from_document(Document&& document) noexcept;
    [[nodiscard]] static ReadResult from_failure(const ReadFailure& failure) noexcept;
    ReadResult(ReadResult&&) noexcept = default;
    ReadResult& operator=(ReadResult&&) noexcept = default;
    ReadResult(const ReadResult&) = delete;
    ReadResult& operator=(const ReadResult&) = delete;
    ~ReadResult() = default;

    [[nodiscard]] bool succeeded() const noexcept { return std::holds_alternative<Document>(state_); }
    // The document; null on failure. Borrowed from this result (move it out
    // to keep it: `Document kept = std::move(*result.document());`).
    [[nodiscard]] const Document* document() const& noexcept { return std::get_if<Document>(&state_); }
    [[nodiscard]] Document* document() & noexcept { return std::get_if<Document>(&state_); }
    Document* document() && = delete;
    // The failure; null on success.
    [[nodiscard]] const ReadFailure* failure() const& noexcept { return std::get_if<ReadFailure>(&state_); }
    const ReadFailure* failure() && = delete;

private:
    explicit ReadResult(Document&& document) noexcept;
    explicit ReadResult(const ReadFailure& failure) noexcept;

    std::variant<Document, ReadFailure> state_;
};

// Caller blocks are aligned to this.
inline constexpr std::size_t block_alignment = stxlib::json_block_alignment;

// The most bytes read() allocates for an input of `input_bytes` under
// `limits`, whatever the input holds: the arena (the input's size) and the
// largest node block any input of that size can ask for. The bounded
// memory test holds read() to it.
[[nodiscard]] std::size_t read_bytes_bound(std::size_t input_bytes, const Limits& limits) noexcept;

// One read over caller blocks. A Reader reads one input; its blocks must
// outlive the document it gives, which borrows them.
class Reader final {
public:
    Reader() noexcept = default;
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    Reader(Reader&&) = delete;
    Reader& operator=(Reader&&) = delete;
    ~Reader() = default;

    // Step 1: the arena block's size (the input's), then prepare. `text`
    // must stay valid and unchanged until read() returns (the read takes
    // its bytes from it, and failures quote positions in it); the arena
    // must not overlap it.
    [[nodiscard]] static std::size_t arena_bytes(std::string_view text) noexcept { return text.size(); }
    [[nodiscard]] ReadFailure prepare(std::string_view text, const Limits& limits, const Options& options,
                                      std::span<char> arena) noexcept;

    // Step 2: the node block's size (a multiple of block_alignment), known
    // after prepare; then read into it.
    [[nodiscard]] std::size_t node_block_bytes() const noexcept { return core_.node_block_bytes(); }
    [[nodiscard]] ReadFailure read(std::span<std::byte> node_block, Document& document) noexcept;

private:
    stxlib::JsonTapeReader core_{};
    std::size_t input_bytes_{0U};
};

} // namespace stx_json
