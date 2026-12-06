#pragma once

// stx_json: the one JSON reader of GUI.Forms, STXlib's consumers and the
// stx packages (RFC 8259), in bounded memory, with a writer beside it
// (writer.hpp). Public types are standard C++ types only.
//
// The document is a flat value tape. Every value, and every member's name,
// is one 16-byte node in one array, in document order of its start (a
// container before its contents). An array's elements, and an object's
// members, are linked by index; a member's name is the node just before
// its value. Strings are decoded in place inside the document's own copy
// of the input, so a document holds the input's bytes once and one node
// per value, whatever its shape. Neither reading, querying, walking,
// writing (Writer::copy) nor destroying a document recurses.
//
// How a read runs (Reader, in two steps over two caller blocks, or read()
// with allocated ones):
//   1. prepare(): checks the limits and the input's size, then copies the
//      input into the arena block (arena_bytes(), the input's size) and, in
//      the same pass, counts the bytes that can introduce a node ('[', '{',
//      ',' and ':'). That count bounds the nodes any parse of this input
//      can write, valid or not (DESIGN.md, "The node bound").
//   2. node_block_bytes(), then read(): one pass of a flat state machine
//      over the arena, with an explicit stack of at most Limits::depth
//      frames, writing nodes, decoding strings in place and checking
//      every rule and limit as it goes.
// The copy-and-count and the string scanner have a scalar reference and a
// 128-bit vector form (SSE2 on x86-64, NEON on arm64), chosen by STXlib's
// process-wide SIMD level (stxlib::simd::selected_level); both give the
// same document for every input, and the fuzz target compares them.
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

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

namespace stx_json {

enum class Error : std::uint8_t {
    none = 0,
    // A limit is zero (Limits::input_bytes and string_bytes may be zero) or
    // depth is above depth_ceiling.
    invalid_limits = 1,
    input_too_large = 2,
    byte_order_mark = 3,
    invalid_utf8 = 4,
    unexpected_end = 5,
    syntax_error = 6,
    // A value starting t, f or n that is not true, false or null.
    invalid_literal = 7,
    invalid_number = 8,
    number_too_long = 9,
    invalid_escape = 10,
    invalid_unicode_escape = 11,
    control_character = 12,
    nul_character = 13,
    string_too_long = 14,
    depth_exceeded = 15,
    value_limit_exceeded = 16,
    member_limit_exceeded = 17,
    duplicate_name = 18,
    content_after_value = 19,
    // read() could not allocate its blocks.
    out_of_memory = 20,
    // Reader only: a block smaller than its step asked for, or misaligned.
    block_too_small = 21,
    // Reader only: a step called out of order.
    misuse = 22,
    // A node past the node bound (DESIGN.md), which the block's size rules
    // out: a defect, never an input's fault.
    internal = 23,
};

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
inline constexpr std::uint32_t depth_ceiling = 1024U;

enum class Duplicates : std::uint8_t {
    // A repeated name is duplicate_name (RFC 8259 section 4: names SHOULD
    // be unique; a repeated name has no agreed meaning).
    refuse = 0,
    // Both members are kept, in document order.
    keep = 1,
};

enum class Scan : std::uint8_t {
    // The kernels of the process's SIMD level (stxlib::simd).
    selected = 0,
    // The scalar reference kernels, for differential tests and benchmarks.
    scalar = 1,
};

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

// What a node is. A member's name is a name node, never handed out as a
// value.
enum class NodeKind : std::uint8_t {
    null_value = 0,
    false_value = 1,
    true_value = 2,
    number = 3,
    string = 4,
    array = 5,
    object = 6,
    name = 7,
};

// Node::flags.
inline constexpr std::uint8_t node_member = 1U;    // a member's value: its name is the node before it
inline constexpr std::uint8_t node_integral = 2U;  // a number without fraction or exponent
inline constexpr std::uint8_t node_negative = 4U;  // a number with a leading '-'

// One node of the tape (16 bytes).
// - number: offset and bytes are its text in the arena (as written);
// - string and name: offset and bytes are its decoded text in the arena;
// - array and object: offset is the index one past its last descendant,
//   bytes its child count (members for an object);
// - next is the next element or member value of the same parent, or 0 for
//   the last (0 is the root, never a child); a name's next is 0.
// A plain aggregate: the reader writes every field of each node it adds,
// and only nodes [0, count) are read.
struct Node final {
    std::uint32_t offset;
    std::uint32_t bytes;
    std::uint32_t next;
    NodeKind kind;
    std::uint8_t flags;
    std::uint16_t reserved;
};
static_assert(sizeof(Node) == 16U, "a node is 16 bytes");

// A reader frame: one open container (16 bytes), kept in the node block.
struct Frame final {
    std::uint32_t container;
    // The last child added (0 while none).
    std::uint32_t last_child;
    std::uint32_t members;
    NodeKind kind;
    std::uint8_t reserved[3];
};
static_assert(sizeof(Frame) == 16U, "a frame is 16 bytes");

struct alignas(16) Chunk final {
    std::byte bytes[16];
};

} // namespace detail

class Reader;
class ReadResult;

// Both steps of a Reader with allocated blocks, which the document then
// owns (defined in reader.cpp; declared here so Document can befriend it).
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
    friend ReadResult read(std::string_view text, const Limits& limits, const Options& options) noexcept;

    [[nodiscard]] const detail::Node& node(ValueRef value) const noexcept;

    std::span<const detail::Node> nodes_;
    const char* arena_{nullptr};
    std::size_t bytes_held_{0U};
    // Set when the document owns its blocks (read()); null when it borrows
    // a Reader's caller blocks.
    std::unique_ptr<char[]> owned_arena_{};
    std::unique_ptr<detail::Chunk[]> owned_nodes_{};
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
inline constexpr std::size_t block_alignment = 16U;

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
    // must stay valid until read() returns (failures quote positions in it).
    [[nodiscard]] static std::size_t arena_bytes(std::string_view text) noexcept { return text.size(); }
    [[nodiscard]] ReadFailure prepare(std::string_view text, const Limits& limits, const Options& options,
                                      std::span<char> arena) noexcept;

    // Step 2: the node block's size (a multiple of block_alignment), known
    // after prepare; then read into it.
    [[nodiscard]] std::size_t node_block_bytes() const noexcept { return node_block_bytes_; }
    [[nodiscard]] ReadFailure read(std::span<std::byte> node_block, Document& document) noexcept;

private:
    enum class Stage : std::uint8_t {
        fresh = 0,
        prepared = 1,
        read = 2,
        failed = 3,
    };

    std::string_view text_{};
    Limits limits_{};
    Options options_{};
    char* arena_{nullptr};
    std::size_t node_capacity_{0U};
    std::size_t name_scratch_capacity_{0U};
    std::size_t node_block_bytes_{0U};
    Stage stage_{Stage::fresh};
};

} // namespace stx_json
