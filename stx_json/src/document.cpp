// Document's queries and the names of the enumerations (json.hpp), over
// the core's tape and number reader (stxlib/json_tape.hpp).

#include "stx_json/json.hpp"

#include <cstdlib>
#include <utility>

namespace stx_json {

namespace {

using detail::Node;
using detail::NodeKind;

// The empty document's one node: a null root.
constexpr Node empty_root{0U, 0U, 0U, NodeKind::null_value, 0U, 0U};
constexpr char empty_arena[1] = {'\0'};

[[nodiscard]] Kind kind_of(const NodeKind kind) noexcept {
    switch (kind) {
    case NodeKind::null_value:
        return Kind::null_value;
    case NodeKind::false_value:
    case NodeKind::true_value:
        return Kind::boolean;
    case NodeKind::number:
        return Kind::number;
    case NodeKind::string:
    case NodeKind::name:
        return Kind::string;
    case NodeKind::array:
        return Kind::array;
    case NodeKind::object:
        return Kind::object;
    default:
        return Kind::null_value;
    }
}

} // namespace

std::string_view error_name(const Error error) noexcept {
    const std::string_view name(stxlib::json_error_text(error));
    return name;
}

std::string_view kind_name(const Kind kind) noexcept {
    switch (kind) {
    case Kind::null_value:
        return "null";
    case Kind::boolean:
        return "boolean";
    case Kind::number:
        return "number";
    case Kind::string:
        return "string";
    case Kind::array:
        return "array";
    case Kind::object:
        return "object";
    default:
        return "unknown";
    }
}

Document::Document() noexcept : nodes_(&empty_root, 1U), arena_(empty_arena) {}

Document::Document(Document&& other) noexcept
    : nodes_(other.nodes_), arena_(other.arena_), bytes_held_(other.bytes_held_),
      owned_arena_(std::move(other.owned_arena_)), owned_nodes_(std::move(other.owned_nodes_)) {
    // The moved-from document is the empty one. The blocks moved keep
    // their addresses, so the spans taken above stay valid.
    other.nodes_ = std::span<const Node>(&empty_root, 1U);
    other.arena_ = empty_arena;
    other.bytes_held_ = 0U;
}

Document& Document::operator=(Document&& other) noexcept {
    if (this == &other) return *this;
    nodes_ = other.nodes_;
    arena_ = other.arena_;
    bytes_held_ = other.bytes_held_;
    owned_arena_ = std::move(other.owned_arena_);
    owned_nodes_ = std::move(other.owned_nodes_);
    other.nodes_ = std::span<const Node>(&empty_root, 1U);
    other.arena_ = empty_arena;
    other.bytes_held_ = 0U;
    return *this;
}

const Node& Document::node(const ValueRef value) const noexcept {
    // A ref is made by this document's queries; one out of range is a
    // programmer error, never input, and continuing would read outside the
    // tape.
    if (value.index >= nodes_.size()) std::abort();
    return nodes_[value.index];
}

std::string_view Document::node_text(const Node& node) const& noexcept {
    const bool has_text = node.kind == NodeKind::number || node.kind == NodeKind::string || node.kind == NodeKind::name;
    if (!has_text) return std::string_view{};
    const std::string_view text(arena_ + node.offset, node.bytes);
    return text;
}

Kind Document::kind(const ValueRef value) const noexcept {
    const Kind answer = kind_of(node(value).kind);
    return answer;
}

bool Document::is(const ValueRef value, const Kind expected) const noexcept {
    const bool same = kind(value) == expected;
    return same;
}

std::optional<bool> Document::boolean(const ValueRef value) const noexcept {
    const NodeKind held = node(value).kind;
    if (held == NodeKind::true_value) return true;
    if (held == NodeKind::false_value) return false;
    return std::nullopt;
}

std::optional<std::string_view> Document::string(const ValueRef value) const& noexcept {
    const Node& held = node(value);
    if (held.kind != NodeKind::string) return std::nullopt;
    const std::string_view text = node_text(held);
    return text;
}

std::optional<std::string_view> Document::number_text(const ValueRef value) const& noexcept {
    const Node& held = node(value);
    if (held.kind != NodeKind::number) return std::nullopt;
    const std::string_view text = node_text(held);
    return text;
}

std::optional<std::int64_t> Document::integer(const ValueRef value) const noexcept {
    const Node& held = node(value);
    if (held.kind != NodeKind::number || (held.flags & detail::node_integral) == 0U) return std::nullopt;
    const std::string_view text = node_text(held);
    stxlib::i64 read = 0;
    if (!stxlib::json_read_signed(text.data(), text.size(), read)) return std::nullopt;
    return static_cast<std::int64_t>(read);
}

std::optional<std::uint64_t> Document::unsigned_integer(const ValueRef value) const noexcept {
    const Node& held = node(value);
    if (held.kind != NodeKind::number || (held.flags & detail::node_integral) == 0U) return std::nullopt;
    const std::string_view text = node_text(held);
    stxlib::u64 read = 0;
    if (!stxlib::json_read_unsigned(text.data(), text.size(), read)) return std::nullopt;
    return static_cast<std::uint64_t>(read);
}

std::optional<double> Document::number(const ValueRef value) const noexcept {
    const Node& held = node(value);
    if (held.kind != NodeKind::number) return std::nullopt;
    const std::string_view text = node_text(held);
    double read = 0.0;
    if (!stxlib::json_read_double(text.data(), text.size(), read)) return std::nullopt;
    return read;
}

std::size_t Document::size(const ValueRef value) const noexcept {
    const Node& held = node(value);
    if (held.kind != NodeKind::array && held.kind != NodeKind::object) return 0U;
    return held.bytes;
}

std::optional<ValueRef> Document::first(const ValueRef container) const noexcept {
    const Node& held = node(container);
    if (held.bytes == 0U) return std::nullopt;
    if (held.kind == NodeKind::array) return ValueRef{container.index + 1U};
    // An object's first node is its first member's name.
    if (held.kind == NodeKind::object) return ValueRef{container.index + 2U};
    return std::nullopt;
}

std::optional<ValueRef> Document::next(const ValueRef child) const noexcept {
    const Node& held = node(child);
    if (held.next == 0U) return std::nullopt;
    return ValueRef{held.next};
}

std::optional<ValueRef> Document::member(const ValueRef object, const std::string_view name) const noexcept {
    if (node(object).kind != NodeKind::object) return std::nullopt;
    const char last = name.empty() ? '\0' : name.back();
    std::uint32_t value = nodes_[object.index].bytes == 0U ? 0U : object.index + 2U;
    while (value != 0U) {
        const Node& key = nodes_[value - 1U];
        if (key.bytes == name.size()) {
            const char* const text = arena_ + key.offset;
            if ((key.bytes == 0U || text[key.bytes - 1U] == last) &&
                std::string_view(text, key.bytes) == name) {
                return ValueRef{value};
            }
        }
        value = nodes_[value].next;
    }
    return std::nullopt;
}

std::optional<std::string_view> Document::key(const ValueRef value) const& noexcept {
    const Node& held = node(value);
    if ((held.flags & detail::node_member) == 0U) return std::nullopt;
    const std::string_view text = node_text(nodes_[value.index - 1U]);
    return text;
}

std::uint32_t Document::subtree_end(const ValueRef value) const noexcept {
    const Node& held = node(value);
    if (held.kind == NodeKind::array || held.kind == NodeKind::object) return held.offset;
    return value.index + 1U;
}

ReadResult::ReadResult(Document&& document) noexcept : state_(std::in_place_type<Document>, std::move(document)) {}

ReadResult::ReadResult(const ReadFailure& failure) noexcept : state_(std::in_place_type<ReadFailure>, failure) {}

ReadResult ReadResult::from_document(Document&& document) noexcept {
    ReadResult result(std::move(document));
    return result;
}

ReadResult ReadResult::from_failure(const ReadFailure& failure) noexcept {
    ReadResult result(failure);
    return result;
}

} // namespace stx_json
