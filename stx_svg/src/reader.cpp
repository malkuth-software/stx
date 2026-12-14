// stx_svg::Reader (include/stx_svg/reader.hpp): the steps, the work block,
// and the walk that counts and then writes a drawing.

#include "stx_svg/reader.hpp"

#include "style.hpp"
#include "values.hpp"

#include "stxlib/path_data.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/view.hpp"
#include "stxlib/xml.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <type_traits>

namespace stx_svg {

namespace detail {

namespace xml = stxlib::xml;

enum class Tag : std::uint8_t {
    text_node = 0,
    svg,
    g,
    defs,
    use,
    symbol,
    switch_group,
    anchor,
    path,
    rect,
    circle,
    ellipse,
    line,
    polyline,
    polygon,
    linear_gradient,
    radial_gradient,
    stop,
    clip_path,
    solid_color,
    style,
    // Not drawn, never counted: title, desc, metadata, and elements of
    // other namespaces (editor data).
    quiet,
    text,
    image,
    pattern,
    marker,
    mask,
    filter,
    foreign_object,
    animation,
    script,
    unknown,
};

struct TagName final {
    std::string_view name;
    Tag tag;
};

constexpr std::array<TagName, 44> tag_names{{
    {"svg", Tag::svg},
    {"g", Tag::g},
    {"defs", Tag::defs},
    {"use", Tag::use},
    {"symbol", Tag::symbol},
    {"switch", Tag::switch_group},
    {"a", Tag::anchor},
    {"path", Tag::path},
    {"rect", Tag::rect},
    {"circle", Tag::circle},
    {"ellipse", Tag::ellipse},
    {"line", Tag::line},
    {"polyline", Tag::polyline},
    {"polygon", Tag::polygon},
    {"linearGradient", Tag::linear_gradient},
    {"radialGradient", Tag::radial_gradient},
    {"stop", Tag::stop},
    {"clipPath", Tag::clip_path},
    {"solidColor", Tag::solid_color},
    {"style", Tag::style},
    {"title", Tag::quiet},
    {"desc", Tag::quiet},
    {"metadata", Tag::quiet},
    {"text", Tag::text},
    {"tspan", Tag::text},
    {"textPath", Tag::text},
    {"textArea", Tag::text},
    {"tbreak", Tag::text},
    {"font", Tag::text},
    {"font-face", Tag::text},
    {"image", Tag::image},
    {"pattern", Tag::pattern},
    {"marker", Tag::marker},
    {"mask", Tag::mask},
    {"filter", Tag::filter},
    {"foreignObject", Tag::foreign_object},
    {"animate", Tag::animation},
    {"set", Tag::animation},
    {"animateTransform", Tag::animation},
    {"animateMotion", Tag::animation},
    {"animateColor", Tag::animation},
    {"discard", Tag::animation},
    {"script", Tag::script},
    {"handler", Tag::script},
}};

Tag classify(std::string_view name) noexcept {
    if (name.substr(0U, 4U) == "svg:") name = name.substr(4U);
    for (const TagName& entry : tag_names) {
        if (entry.name == name) return entry.tag;
    }
    if (name == "listener" || name == "audio" || name == "video" || name == "prefetch") return Tag::script;
    // Filter primitives sit inside a filter, which is skipped whole.
    if (name.find(':') != std::string_view::npos) return Tag::quiet;
    return Tag::unknown;
}

bool is_shape(const Tag tag) noexcept {
    const bool shape = tag == Tag::path || tag == Tag::rect || tag == Tag::circle || tag == Tag::ellipse ||
                       tag == Tag::line || tag == Tag::polyline || tag == Tag::polygon;
    return shape;
}

bool is_gradient(const Tag tag) noexcept {
    const bool gradient = tag == Tag::linear_gradient || tag == Tag::radial_gradient;
    return gradient;
}

struct IdEntry final {
    std::string_view id{};
    std::uint32_t node{0U};
};

struct IdOrder final {
    bool operator()(const IdEntry& left, const IdEntry& right) const noexcept {
        if (left.id != right.id) return left.id < right.id;
        return left.node < right.node;
    }
};

// A shape's path, written once whatever the number of uses.
struct PathEntry final {
    std::uint32_t node{0U};
    std::uint32_t path{no_index};
    Box box{};
    bool done{false};
};

enum class GradientState : std::uint8_t {
    unresolved = 0,
    gradient = 1,
    // No stops: paints nothing.
    none = 2,
    // A zero-length vector or radius: the last stop's colour.
    last_stop = 3,
};

struct GradientEntry final {
    std::uint32_t node{0U};
    GradientState state{GradientState::unresolved};
    std::uint32_t gradient{no_index};
    bool bounding_box_units{true};
    Map transform{};
    Colour last_colour{};
    std::uint32_t last_slot{no_index};
    float last_opacity{1.0F};
};

enum class FrameKind : std::uint8_t {
    container = 0,
    use = 1,
    // A mask's content, written to the mask draws table.
    mask_content = 2,
};

// A mask resolved for an element (Walker::mask_for), its content still to
// be written after the element: the record, the mask element and the map
// its content is drawn through.
struct PendingMask final {
    std::uint32_t record{no_index};
    std::uint32_t node{0U};
    Map content_map{};
};

struct WalkFrame final {
    std::uint32_t node{0U};
    // The next child to visit; 0 for none (node 0 is the root, never a
    // child).
    std::uint32_t next{0U};
    Style style{};
    Map map{};
    float viewport_width{100.0F};
    float viewport_height{100.0F};
    std::uint32_t use_depth{0U};
    std::uint32_t use_target{0U};
    FrameKind kind{FrameKind::container};
    bool group_open{false};
    // A container's mask, written when the container closes; for a
    // mask_content frame, the mask being written.
    PendingMask mask{};
    bool single{false};
    bool switch_group{false};
    bool switch_taken{false};
    bool selected{false};
    bool text_content{false};
};

struct SlotKey final {
    std::string_view name{};
    std::uint32_t index{no_index};
};

inline constexpr std::size_t slot_ceiling = 256U;

// A use or mask chain can require the full stack, even for a small file.
// Only pushed frames are live. The empty slot constructor touches no
// bytes, and a new push replaces a trivially destructible old frame.
union FrameSlot {
    WalkFrame frame;
    FrameSlot() noexcept {}
};
static_assert(std::is_trivially_destructible_v<WalkFrame>);

struct Frames final {
    std::span<FrameSlot> slots{};
    [[nodiscard]] WalkFrame& operator[](std::size_t index) const noexcept { return slots[index].frame; }
};

// What inspect() lays out in the work block.
struct ReaderTables final {
    std::span<Tag> tags{};
    std::span<float> advances{};
    std::span<TextPosition> positions{};
    std::span<IdEntry> ids{};
    std::span<Rule> rules{};
    std::span<PathEntry> paths{};
    std::span<GradientEntry> gradients{};
    Frames frames{};
    std::span<stxlib::path_data::Verb> scratch_verbs{};
    std::span<stxlib::path_data::Point> scratch_points{};
    // What reading the style sheets skipped (unsupported selectors and
    // at-rules), added to the drawing's diagnostics when it is written.
    Diagnostics rule_diagnostics{};
};

std::string_view view_of(const stxlib::TextView text) noexcept {
    const std::string_view view(text.data(), text.count());
    return view;
}

std::size_t rounded16(const std::size_t bytes) noexcept {
    const std::size_t rounded = (bytes + 15U) & ~static_cast<std::size_t>(15U);
    return rounded;
}

std::size_t rounded8(const std::size_t bytes) noexcept {
    const std::size_t rounded = (bytes + 7U) & ~static_cast<std::size_t>(7U);
    return rounded;
}

xml::Limits xml_limits(const std::size_t input, const Limits& limits) noexcept {
    xml::Limits result{};
    result.maximum_input_bytes = input == 0U ? 1U : input;
    result.maximum_depth = limits.depth;
    result.maximum_elements = limits.elements;
    result.maximum_attributes_per_element = 256U;
    result.maximum_name_bytes = 256U;
    result.maximum_value_bytes = limits.value_bytes < result.maximum_input_bytes ? limits.value_bytes
                                                                                : result.maximum_input_bytes;
    result.maximum_expansion_bytes = result.maximum_input_bytes;
    return result;
}

// A drawing consumes decoded values and links, never source spans.
// The XML reader computes refusal positions independently of the two
// optional location tables. Keep sizing and construction on one plan.
xml::StorageLimits drawing_storage(const xml::Limits& limits) noexcept {
    xml::StorageLimits plan = xml::storage_limits_for(limits, xml::ReadMode::lenient);
    plan.locations = false;
    return plan;
}

bool valid_limits(const Limits& limits) noexcept {
    const bool valid = limits.input_bytes != 0U && limits.depth != 0U && limits.depth <= xml::depth_ceiling &&
                       limits.elements != 0U && limits.value_bytes != 0U && limits.slots <= slot_ceiling &&
                       limits.group_depth != 0U && limits.visits != 0U;
    return valid;
}

// Queries on the document by node index.
class Nodes final {
public:
    explicit Nodes(const xml::Document& document) noexcept : document_(&document) {}

    [[nodiscard]] bool element(const std::uint32_t node) const noexcept {
        const bool result = (*document_).is_element(xml::NodeRef{node});
        return result;
    }
    [[nodiscard]] std::string_view name(const std::uint32_t node) const noexcept {
        const std::string_view result = view_of((*document_).name(xml::NodeRef{node}));
        return result;
    }
    [[nodiscard]] std::string_view text(const std::uint32_t node) const noexcept {
        const std::string_view result = view_of((*document_).text(xml::NodeRef{node}));
        return result;
    }
    [[nodiscard]] std::size_t attribute_count(const std::uint32_t node) const noexcept {
        const std::size_t count = (*document_).attribute_count(xml::NodeRef{node});
        return count;
    }
    [[nodiscard]] std::string_view attribute_name(const std::uint32_t node, const std::size_t index) const noexcept {
        const std::string_view result = view_of((*document_).attribute_name(xml::NodeRef{node}, index));
        return result;
    }
    [[nodiscard]] std::string_view attribute_value(const std::uint32_t node, const std::size_t index) const noexcept {
        const std::string_view result = view_of((*document_).attribute_value(xml::NodeRef{node}, index));
        return result;
    }
    // The attribute's value; `found` false (and empty) without it.
    [[nodiscard]] std::string_view attribute(const std::uint32_t node, const std::string_view wanted,
                                             bool& found) const noexcept {
        const std::size_t count = attribute_count(node);
        for (std::size_t index = 0U; index < count; ++index) {
            if (attribute_name(node, index) == wanted) {
                found = true;
                const std::string_view value = attribute_value(node, index);
                return value;
            }
        }
        found = false;
        return std::string_view();
    }
    [[nodiscard]] std::string_view attribute(const std::uint32_t node, const std::string_view wanted) const noexcept {
        bool found = false;
        const std::string_view value = attribute(node, wanted, found);
        return value;
    }
    [[nodiscard]] std::string_view href(const std::uint32_t node) const noexcept {
        bool found = false;
        std::string_view value = attribute(node, "href", found);
        if (!found) value = attribute(node, "xlink:href", found);
        return value;
    }
    [[nodiscard]] std::uint32_t first_child(const std::uint32_t node) const noexcept {
        const stxlib::Optional<xml::NodeRef> child = (*document_).first_child(xml::NodeRef{node});
        const xml::NodeRef* const ref = child.value();
        const std::uint32_t result = ref == nullptr ? 0U : (*ref).index;
        return result;
    }
    [[nodiscard]] std::uint32_t next_sibling(const std::uint32_t node) const noexcept {
        const stxlib::Optional<xml::NodeRef> sibling = (*document_).next_sibling(xml::NodeRef{node});
        const xml::NodeRef* const ref = sibling.value();
        const std::uint32_t result = ref == nullptr ? 0U : (*ref).index;
        return result;
    }
    [[nodiscard]] std::size_t node_count() const noexcept { return (*document_).node_count(); }
    // The element holding `node`; no_index for the root.
    [[nodiscard]] std::uint32_t parent(const std::uint32_t node) const noexcept {
        const stxlib::Optional<xml::NodeRef> holder = (*document_).parent(xml::NodeRef{node});
        const xml::NodeRef* const ref = holder.value();
        const std::uint32_t result = ref == nullptr ? no_index : (*ref).index;
        return result;
    }

private:
    const xml::Document* document_;
};

// The counts of one table's limit.
ReadError table_refusal(const Table table) noexcept {
    ReadError error = ReadError::draws_exceeded;
    switch (table) {
    case Table::verbs: error = ReadError::verbs_exceeded; break;
    case Table::points: error = ReadError::points_exceeded; break;
    case Table::gradients:
    case Table::stops:
    case Table::samples: error = ReadError::gradients_exceeded; break;
    case Table::slots: error = ReadError::slots_exceeded; break;
    case Table::names: error = ReadError::names_exceeded; break;
    default: break;
    }
    return error;
}

std::uint32_t capped(const std::uint64_t value) noexcept {
    const std::uint32_t result = value > 0xFFFFFFF0ULL ? 0xFFFFFFF0U : static_cast<std::uint32_t>(value);
    return result;
}

Box union_box(const Box& left, const Box& right) noexcept {
    if (left.left > left.right) return right;
    if (right.left > right.right) return left;
    const Box result{left.left < right.left ? left.left : right.left, left.top < right.top ? left.top : right.top,
                     left.right > right.right ? left.right : right.right,
                     left.bottom > right.bottom ? left.bottom : right.bottom};
    return result;
}

Box widened(const Box& box, const float by) noexcept {
    if (box.left > box.right) return box;
    const Box result{box.left - by, box.top - by, box.right + by, box.bottom + by};
    return result;
}

Map translation(const float x, const float y) noexcept {
    const Map map{1.0F, 0.0F, 0.0F, 1.0F, x, y};
    return map;
}

// The walk: one function, counting (inspect) or writing (write).
class Walker final {
public:
    Walker(const xml::Document& document, ReaderTables& tables, const Limits& limits, const bool counting,
           std::span<std::byte> block, const Counts& capacity, ReadOptions options) noexcept
        : nodes_(document), tables_(tables), limits_(limits), counting_(counting), block_(block),
          capacity_(capacity), options_(options) {
        const std::uint64_t draws = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::verbs)] = limits.verbs;
        table_limits_[static_cast<std::size_t>(Table::points)] = limits.points;
        table_limits_[static_cast<std::size_t>(Table::paths)] = capped(draws * 2U);
        table_limits_[static_cast<std::size_t>(Table::maps)] = capped(draws * 2U);
        table_limits_[static_cast<std::size_t>(Table::paints)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::strokes)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::draws)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::gradients)] = limits.gradients;
        table_limits_[static_cast<std::size_t>(Table::stops)] = capped(static_cast<std::uint64_t>(limits.gradients) *
                                                                       maximum_stops);
        table_limits_[static_cast<std::size_t>(Table::samples)] = capped(
            static_cast<std::uint64_t>(limits.gradients) * ramp_sample_count(maximum_stops));
        table_limits_[static_cast<std::size_t>(Table::clips)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::clip_shapes)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::slots)] = limits.slots;
        table_limits_[static_cast<std::size_t>(Table::labels)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::names)] = limits.name_bytes;
        table_limits_[static_cast<std::size_t>(Table::masks)] = limits.draws;
        table_limits_[static_cast<std::size_t>(Table::mask_draws)] = limits.draws;
        if (!counting) {
            std::size_t offset = rounded8(sizeof(DrawingHeader));
            for (std::size_t index = 0U; index < table_count; ++index) {
                offsets_[index] = offset;
                offset += rounded8(static_cast<std::size_t>(capacity.entries[index]) * record_size(index));
            }
        }
    }

    [[nodiscard]] ReadError run() noexcept;

    [[nodiscard]] const Counts& counts() const noexcept { return counts_; }
    [[nodiscard]] const Diagnostics& diagnostics() const noexcept { return diagnostics_; }
    [[nodiscard]] const stx_svg::Frame& frame() const noexcept { return frame_; }
    [[nodiscard]] std::size_t offset(const std::size_t table) const noexcept { return offsets_[table]; }

private:
    static std::size_t record_size(const std::size_t table) noexcept {
        constexpr std::array<std::size_t, table_count> sizes{
            sizeof(Verb),  sizeof(Point),     sizeof(Path), sizeof(Map),   sizeof(Paint),
            sizeof(Stroke), sizeof(Draw),     sizeof(Gradient), sizeof(Stop), sizeof(std::uint32_t),
            sizeof(Clip),  sizeof(ClipShape), sizeof(Slot), sizeof(Label), sizeof(char),
            sizeof(Mask),  sizeof(Draw)};
        return sizes[table];
    }

    // Takes `count` entries of `table`, returning the first's index, or
    // no_index with error_ set.
    std::uint32_t reserve(const Table table, const std::uint32_t count) noexcept {
        if (error_ != ReadError::none) return no_index;
        const std::size_t index = static_cast<std::size_t>(table);
        const std::uint64_t first = counts_.entries[index];
        const std::uint64_t end = first + count;
        if (end > table_limits_[index]) {
            error_ = table_refusal(table);
            return no_index;
        }
        if (!counting_ && end > capacity_.entries[index]) {
            error_ = ReadError::internal;
            return no_index;
        }
        counts_.entries[index] = static_cast<std::uint32_t>(end);
        return static_cast<std::uint32_t>(first);
    }

    // The storage of entry `at` of `table` (writing only).
    template <typename Record>
    Record* record_at(const Table table, const std::uint32_t at) noexcept {
        std::byte* const base = block_.data() + offsets_[static_cast<std::size_t>(table)];
        Record* const record = reinterpret_cast<Record*>(base) + at;
        return record;
    }

    template <typename Record>
    std::uint32_t append(const Table table, const Record& record) noexcept {
        const std::uint32_t at = reserve(table, 1U);
        if (at == no_index) return no_index;
        if (!counting_) std::memcpy(record_at<Record>(table, at), &record, sizeof(Record));
        return at;
    }

    std::uint32_t append_name(const std::string_view text) noexcept {
        const std::uint32_t at = reserve(Table::names, static_cast<std::uint32_t>(text.size()));
        if (at == no_index) return no_index;
        if (!counting_ && !text.empty()) std::memcpy(record_at<char>(Table::names, at), text.data(), text.size());
        return at;
    }

    void fail(const ReadError error) noexcept {
        if (error_ == ReadError::none) error_ = error;
    }

    void skip(const Skipped kind) noexcept { count_skipped(diagnostics_, kind); }

    float length(const std::uint32_t node, const std::string_view name, const Axis axis, const float fallback,
                 const float width, const float height) noexcept {
        bool found = false;
        const std::string_view text = nodes_.attribute(node, name, found);
        if (!found) return fallback;
        Length value{};
        if (!parse_length(text, value)) {
            skip(Skipped::invalid_value);
            return fallback;
        }
        bool font_relative = false;
        const float result = static_cast<float>(resolve_length(value, width, height, axis, font_relative));
        if (font_relative) skip(Skipped::font_relative_length);
        return result;
    }

    float resolved(const Length& value, const Axis axis, const float width, const float height) noexcept {
        bool font_relative = false;
        const float result = static_cast<float>(resolve_length(value, width, height, axis, font_relative));
        if (font_relative) skip(Skipped::font_relative_length);
        return result;
    }

    Map transform_of(const std::uint32_t node, const std::string_view attribute) noexcept {
        bool found = false;
        const std::string_view text = nodes_.attribute(node, attribute, found);
        Map map{};
        if (found && !parse_transform(text, map)) skip(Skipped::invalid_value);
        return map;
    }

    std::uint32_t find_id(const std::string_view id) const noexcept {
        const std::span<const IdEntry> ids = tables_.ids;
        std::size_t low = 0U;
        std::size_t high = ids.size();
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2U;
            if (ids[middle].id < id) {
                low = middle + 1U;
            } else {
                high = middle;
            }
        }
        if (low < ids.size() && ids[low].id == id) return ids[low].node;
        return no_index;
    }

    // An element path from the root: XPath's child steps, each an element
    // name and its 1-based position among the siblings of that name ("/svg/g[2]/path",
    // the position 1 when left out). no_index for a path that names nothing
    // or does not parse.
    std::uint32_t find_path(std::string_view path) const noexcept {
        std::uint32_t node = no_index;
        while (!path.empty()) {
            if (path.front() != '/') return no_index;
            path.remove_prefix(1U);
            const std::size_t end = path.find('/');
            std::string_view step = path.substr(0U, end);
            path = end == std::string_view::npos ? std::string_view() : path.substr(end);
            std::uint32_t position = 1U;
            const std::size_t open = step.find('[');
            if (open != std::string_view::npos) {
                if (step.back() != ']' || open + 2U > step.size() - 1U) return no_index;
                const std::string_view digits = step.substr(open + 1U, step.size() - open - 2U);
                position = 0U;
                for (const char digit : digits) {
                    if (digit < '0' || digit > '9' || position > 100000U) return no_index;
                    position = position * 10U + static_cast<std::uint32_t>(digit - '0');
                }
                step = step.substr(0U, open);
            }
            if (step.empty() || position == 0U) return no_index;
            if (node == no_index) {
                // The first step names the root element.
                if (position != 1U || nodes_.name(0U) != step) return no_index;
                node = 0U;
                continue;
            }
            std::uint32_t found = no_index;
            for (std::uint32_t child = nodes_.first_child(node); child != 0U; child = nodes_.next_sibling(child)) {
                if (!nodes_.element(child) || nodes_.name(child) != step) continue;
                --position;
                if (position == 0U) {
                    found = child;
                    break;
                }
            }
            if (found == no_index) return no_index;
            node = found;
        }
        return node;
    }

    // With an element selected, whether walking `node` can draw any of it:
    // the selected element itself, an element holding it, or a use whose
    // target is one of those. The rest of the document is neither walked
    // nor counted, so an item's drawing depends on the item, the elements
    // holding it and what they reference, and on nothing else.
    bool leads_to_selection(const std::uint32_t node, const Tag tag) const noexcept {
        std::uint32_t target = node;
        if (tag == Tag::use) {
            std::string_view id{};
            target = parse_href(nodes_.href(node), id) ? find_id(id) : no_index;
            if (target == no_index) return false;
        }
        for (std::uint32_t at = selected_; at != no_index; at = nodes_.parent(at)) {
            if (at == node || at == target) return true;
        }
        return false;
    }

    void compute_style(const std::uint32_t node, const Style& parent, Style& style) noexcept {
        style = inherit_from(parent);
        const std::size_t count = nodes_.attribute_count(node);
        std::string_view id{};
        std::string_view classes{};
        std::string_view inline_style{};
        for (std::size_t index = 0U; index < count; ++index) {
            const std::string_view name = nodes_.attribute_name(node, index);
            const std::string_view value = nodes_.attribute_value(node, index);
            if (name == "id") {
                id = value;
            } else if (name == "class") {
                classes = value;
            } else if (name == "style") {
                inline_style = value;
            } else if (is_presentation_attribute(name)) {
                apply_declaration(style, parent, name, value, diagnostics_);
            }
        }
        if (!tables_.rules.empty()) {
            std::array<std::uint32_t, maximum_matches> matches{};
            std::string_view type = nodes_.name(node);
            if (type.substr(0U, 4U) == "svg:") type = type.substr(4U);
            const std::size_t matched = match_rules(tables_.rules, type, id, classes, matches, diagnostics_);
            for (std::size_t index = 0U; index < matched; ++index) {
                apply_declarations(style, parent, tables_.rules[matches[index]].block, diagnostics_);
            }
        }
        if (!inline_style.empty()) apply_declarations(style, parent, inline_style, diagnostics_);
    }

    std::uint32_t map_index(const Map& map) noexcept {
        if (have_last_map_ && same_map(map, last_map_)) return last_map_index_;
        const std::uint32_t index = append(Table::maps, map);
        last_map_ = map;
        last_map_index_ = index;
        have_last_map_ = index != no_index;
        return index;
    }

    std::uint32_t slot_index(const std::string_view name, const Colour fallback, const bool current) noexcept {
        for (std::size_t index = 0U; index < slot_count_; ++index) {
            if (slot_keys_[index].name == name) return slot_keys_[index].index;
        }
        if (slot_count_ >= slot_keys_.size()) {
            fail(ReadError::slots_exceeded);
            return no_index;
        }
        const std::uint32_t name_offset = append_name(name);
        Slot slot{};
        slot.name_offset = name_offset;
        slot.name_bytes = static_cast<std::uint32_t>(name.size());
        slot.fallback = fallback;
        slot.current_colour = current ? 1U : 0U;
        const std::uint32_t index = append(Table::slots, slot);
        if (index == no_index) return no_index;
        slot_keys_[slot_count_] = SlotKey{name, index};
        ++slot_count_;
        return index;
    }

    // A colour-only paint spec (a stop's or a solidColor's) as a colour or
    // a slot.
    void colour_or_slot(const PaintSpec& spec, const Colour current, Colour& colour, std::uint32_t& slot) noexcept {
        slot = no_index;
        colour = spec.colour;
        if (spec.kind == PaintSpecKind::current_colour) {
            colour = current;
            slot = slot_index("currentColor", current, true);
        } else if (spec.kind == PaintSpecKind::variable) {
            colour = fallback_colour(spec, current);
            slot = slot_index(spec.reference, colour, false);
        }
    }

    static Colour fallback_colour(const PaintSpec& spec, const Colour current) noexcept {
        Colour colour{0U, 0U, 0U, 0U};
        if (spec.fallback_kind == PaintSpecKind::colour) colour = spec.fallback;
        if (spec.fallback_kind == PaintSpecKind::current_colour) colour = current;
        return colour;
    }

    std::uint32_t label_for(const std::uint32_t node) noexcept {
        bool has_id = false;
        bool has_class = false;
        const std::string_view id = nodes_.attribute(node, "id", has_id);
        const std::string_view classes = nodes_.attribute(node, "class", has_class);
        if (!has_id && !has_class) return no_index;
        Label label{};
        label.id_offset = append_name(id);
        label.id_bytes = static_cast<std::uint32_t>(id.size());
        label.class_offset = append_name(classes);
        label.class_bytes = static_cast<std::uint32_t>(classes.size());
        if (error_ != ReadError::none) return no_index;
        const std::uint32_t index = append(Table::labels, label);
        return index;
    }

    PathEntry* path_entry(const std::uint32_t node) noexcept {
        const std::span<PathEntry> paths = tables_.paths;
        std::size_t low = 0U;
        std::size_t high = paths.size();
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2U;
            if (paths[middle].node < node) {
                low = middle + 1U;
            } else {
                high = middle;
            }
        }
        if (low < paths.size() && paths[low].node == node) return &paths[low];
        return nullptr;
    }

    GradientEntry* gradient_entry(const std::uint32_t node) noexcept {
        const std::span<GradientEntry> gradients = tables_.gradients;
        std::size_t low = 0U;
        std::size_t high = gradients.size();
        while (low < high) {
            const std::size_t middle = low + (high - low) / 2U;
            if (gradients[middle].node < node) {
                low = middle + 1U;
            } else {
                high = middle;
            }
        }
        if (low < gradients.size() && gradients[low].node == node) return &gradients[low];
        return nullptr;
    }

    // Writes a path of the given verbs, its points written by the caller
    // through `points` (writing only); returns the path's index.
    std::uint32_t begin_path(const std::uint32_t verb_count, const std::uint32_t point_count, std::uint32_t& first_verb,
                             std::uint32_t& first_point) noexcept {
        first_verb = reserve(Table::verbs, verb_count);
        first_point = reserve(Table::points, point_count);
        if (first_verb == no_index || first_point == no_index) return no_index;
        return 0U;
    }

    void finish_path(PathEntry& entry, const std::uint32_t first_verb, const std::uint32_t verb_count,
                     const std::uint32_t first_point, const std::uint32_t point_count, const Box& box) noexcept {
        Path path{};
        path.first_verb = first_verb;
        path.verb_count = verb_count;
        path.first_point = first_point;
        path.point_count = point_count;
        path.box = box;
        entry.path = append(Table::paths, path);
        entry.box = box;
    }

    void put_verbs(const std::uint32_t first, const std::span<const Verb> verbs) noexcept {
        if (counting_) return;
        if (!verbs.empty()) {
            std::memcpy(record_at<Verb>(Table::verbs, first), verbs.data(), verbs.size_bytes());
        }
    }

    void put_points(const std::uint32_t first, const std::span<const Point> points) noexcept {
        if (counting_) return;
        if (!points.empty()) {
            std::memcpy(record_at<Point>(Table::points, first), points.data(), points.size_bytes());
        }
    }

    void build_d(const std::uint32_t node, PathEntry& entry) noexcept;
    void build_rect(const std::uint32_t node, PathEntry& entry, float width, float height) noexcept;
    void build_ellipse(const std::uint32_t node, const Tag tag, PathEntry& entry, float width, float height) noexcept;
    void build_line(const std::uint32_t node, PathEntry& entry, float width, float height) noexcept;
    void build_poly(const std::uint32_t node, bool closed, PathEntry& entry) noexcept;

    // The shape's path (built on its first use).
    const PathEntry* path_for(const std::uint32_t node, const Tag tag, const float width, const float height) noexcept {
        PathEntry* const entry = path_entry(node);
        if (entry == nullptr) return nullptr;
        if (!(*entry).done) {
            (*entry).done = true;
            switch (tag) {
            case Tag::path: build_d(node, *entry); break;
            case Tag::rect: build_rect(node, *entry, width, height); break;
            case Tag::circle:
            case Tag::ellipse: build_ellipse(node, tag, *entry, width, height); break;
            case Tag::line: build_line(node, *entry, width, height); break;
            case Tag::polyline: build_poly(node, false, *entry); break;
            case Tag::polygon: build_poly(node, true, *entry); break;
            default: break;
            }
        }
        if ((*entry).path == no_index) return nullptr;
        return entry;
    }

    void resolve_gradient(GradientEntry& entry, float width, float height) noexcept;
    bool paint_for(const PaintSpec& spec, const Style& style, const Box& box, float width, float height,
                   std::uint32_t& paint) noexcept;
    std::uint32_t clip_for(std::string_view id, const Map& map, const Box& box, bool box_allowed, std::uint32_t level,
                           float width, float height) noexcept;
    std::uint32_t stroke_for(const Style& style, float width, float height) noexcept;

    // A draw, into the mask draws table while a mask's content is written.
    std::uint32_t append_draw(const Draw& draw) noexcept {
        const Table table = mask_depth_ > 0U ? Table::mask_draws : Table::draws;
        const std::uint32_t at = append(table, draw);
        return at;
    }

    bool open_group(const float opacity, const std::uint32_t clip, const std::uint32_t label,
                    const std::uint32_t mask) noexcept {
        if (group_depth_ >= limits_.group_depth) {
            fail(ReadError::depth_exceeded);
            return false;
        }
        Draw draw{};
        draw.kind = DrawKind::begin_group;
        draw.opacity = opacity;
        draw.clip = clip;
        draw.label = label;
        draw.mask = mask;
        if (clip != no_index) draw.box = clip_box(clip);
        if (append_draw(draw) == no_index) return false;
        ++group_depth_;
        return true;
    }

    void close_group() noexcept {
        Draw draw{};
        draw.kind = DrawKind::end_group;
        (void)append_draw(draw);
        if (group_depth_ > 0U) --group_depth_;
    }

    // A length in bounding-box units: a number or a percentage of the box.
    float fraction(const std::uint32_t node, const std::string_view name, const float fallback) noexcept {
        bool found = false;
        const std::string_view text = nodes_.attribute(node, name, found);
        if (!found) return fallback;
        Length value{};
        if (!parse_length(text, value) || (value.unit != Unit::number && value.unit != Unit::percent)) {
            skip(Skipped::invalid_value);
            return fallback;
        }
        const double scaled = value.unit == Unit::percent ? value.value / 100.0 : value.value;
        return static_cast<float>(scaled);
    }

    PendingMask mask_for(std::string_view id, const Map& map, const Box& box, bool box_known, float width,
                         float height) noexcept;
    bool begin_mask_content(const PendingMask& mask, const WalkFrame& parent) noexcept;
    void end_mask_content(const WalkFrame& frame) noexcept;

    Box clip_box(const std::uint32_t clip) noexcept {
        if (counting_ || clip == no_index) return Box{};
        const Box box = (*record_at<Clip>(Table::clips, clip)).box;
        return box;
    }

    WalkFrame* push_frame() noexcept {
        if (top_ >= tables_.frames.slots.size()) {
            fail(ReadError::depth_exceeded);
            return nullptr;
        }
        WalkFrame* const frame = new (&tables_.frames.slots[top_].frame) WalkFrame{};
        ++top_;
        return frame;
    }

    bool open_container(const std::uint32_t node, const Style& style, const Map& map, const float width,
                        const float height, const std::uint32_t first_child, WalkFrame& frame) noexcept;
    void visit(std::uint32_t node) noexcept;
    void visit_use(std::uint32_t node, const Style& style, const Map& map) noexcept;
    void visit_viewport(std::uint32_t node, Tag tag, const Style& style, const Map& map) noexcept;
    bool positions(const WalkFrame& frame, TextStyle& text) noexcept;
    void position_text(std::uint32_t node, const WalkFrame& frame) noexcept;
    void text_node(std::uint32_t node, const WalkFrame& frame) noexcept;
    void draw_shape(std::uint32_t node, Tag tag, const Style& style, const Map& map,
                    const PathEntry* text_path = nullptr) noexcept;
    bool read_root() noexcept;

    Nodes nodes_;
    ReaderTables& tables_;
    const Limits& limits_;
    bool counting_;
    std::span<std::byte> block_;
    Counts capacity_;
    Counts counts_{};
    std::array<std::uint64_t, table_count> table_limits_{};
    std::array<std::size_t, table_count> offsets_{};
    Diagnostics diagnostics_{};
    stx_svg::Frame frame_{};
    ReadError error_{ReadError::none};
    std::size_t top_{0U};
    std::uint32_t visits_{0U};
    std::uint32_t group_depth_{0U};
    // Open mask_content frames: draws go to the mask draws table.
    std::uint32_t mask_depth_{0U};
    std::array<SlotKey, slot_ceiling> slot_keys_{};
    std::size_t slot_count_{0U};
    Map last_map_{};
    std::uint32_t last_map_index_{no_index};
    bool have_last_map_{false};
    ReadOptions options_{};
    std::uint32_t selected_{no_index};
    std::size_t text_bytes_{};
    std::size_t chunks_{};
    std::size_t current_chunk_{};
    float anchor_{};
    Point pen_{};
    bool preceding_{};
    bool space_{};
};

Box box_of(const std::span<const Point> points) noexcept {
    Box box{};
    for (const Point& point : points) {
        if (box.left > box.right) {
            box = Box{point.x, point.y, point.x, point.y};
            continue;
        }
        if (point.x < box.left) box.left = point.x;
        if (point.y < box.top) box.top = point.y;
        if (point.x > box.right) box.right = point.x;
        if (point.y > box.bottom) box.bottom = point.y;
    }
    return box;
}

void Walker::build_d(const std::uint32_t node, PathEntry& entry) noexcept {
    const std::string_view text = nodes_.attribute(node, "d");
    const stxlib::View<char> view(text.data(), text.size());
    // The census sized both arrays for the largest path in this file.
    // Decode straight into that storage and consume only the valid prefix.
    const stxlib::MutableView<stxlib::path_data::Verb> verbs(tables_.scratch_verbs.data(), tables_.scratch_verbs.size());
    const stxlib::MutableView<stxlib::path_data::Point> points(tables_.scratch_points.data(), tables_.scratch_points.size());
    const stxlib::path_data::Result read = stxlib::path_data::read(view, verbs, points);
    if (read.problem == stxlib::path_data::Problem::storage_exceeded) {
        fail(ReadError::internal);
        return;
    }
    if (!read.succeeded() && !text.empty()) { skip(Skipped::invalid_path); }
    if (read.verb_count < 2U) { return; }
    const std::uint32_t verb_count = static_cast<std::uint32_t>(read.verb_count);
    const std::uint32_t point_count = static_cast<std::uint32_t>(read.point_count);
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(verb_count, point_count, first_verb, first_point) == no_index) { return; }
    Box box{};
    for (std::uint32_t index = 0U; index < point_count; ++index) {
        const stxlib::path_data::Point& source = tables_.scratch_points[index];
        const Point point{static_cast<float>(source.x), static_cast<float>(source.y)};
        box = union_box(box, Box{point.x, point.y, point.x, point.y});
        if (!counting_) *record_at<Point>(Table::points, first_point + index) = point;
    }
    if (!counting_) {
        for (std::uint32_t index = 0U; index < verb_count; ++index) {
            *record_at<Verb>(Table::verbs, first_verb + index) = static_cast<Verb>(tables_.scratch_verbs[index]);
        }
    }
    finish_path(entry, first_verb, verb_count, first_point, point_count, box);
}

void Walker::build_rect(const std::uint32_t node, PathEntry& entry, const float width, const float height) noexcept {
    const float x = length(node, "x", Axis::x, 0.0F, width, height);
    const float y = length(node, "y", Axis::y, 0.0F, width, height);
    const float w = length(node, "width", Axis::x, 0.0F, width, height);
    const float h = length(node, "height", Axis::y, 0.0F, width, height);
    if (!(w > 0.0F) || !(h > 0.0F)) return;
    bool has_rx = false;
    bool has_ry = false;
    (void)nodes_.attribute(node, "rx", has_rx);
    (void)nodes_.attribute(node, "ry", has_ry);
    float rx = length(node, "rx", Axis::x, 0.0F, width, height);
    float ry = length(node, "ry", Axis::y, 0.0F, width, height);
    // SVG 1.1 9.2: a missing radius takes the other's; both clamp to half
    // the side.
    if (!has_rx) rx = ry;
    if (!has_ry) ry = rx;
    if (rx < 0.0F) rx = 0.0F;
    if (ry < 0.0F) ry = 0.0F;
    if (rx > w / 2.0F) rx = w / 2.0F;
    if (ry > h / 2.0F) ry = h / 2.0F;
    const bool rounded = rx > 0.0F && ry > 0.0F;
    const std::uint32_t verb_count = rounded ? 10U : 5U;
    const std::uint32_t point_count = rounded ? 17U : 4U;
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(verb_count, point_count, first_verb, first_point) == no_index) return;
    const Box box{x, y, x + w, y + h};
    if (!rounded) {
        const std::array<Verb, 5> verbs{Verb::move, Verb::line, Verb::line, Verb::line, Verb::close};
        const std::array<Point, 4> points{Point{x, y}, Point{x + w, y}, Point{x + w, y + h}, Point{x, y + h}};
        put_verbs(first_verb, verbs);
        put_points(first_point, points);
    } else {
        constexpr float kappa = 0.5522847498307936F;
        const float kx = rx * kappa;
        const float ky = ry * kappa;
        const float right = x + w;
        const float bottom = y + h;
        const std::array<Verb, 10> verbs{Verb::move, Verb::line, Verb::cubic, Verb::line, Verb::cubic,
                                         Verb::line, Verb::cubic, Verb::line, Verb::cubic, Verb::close};
        const std::array<Point, 17> points{
            Point{x + rx, y},           Point{right - rx, y},          Point{right - rx + kx, y},
            Point{right, y + ry - ky},  Point{right, y + ry},          Point{right, bottom - ry},
            Point{right, bottom - ry + ky}, Point{right - rx + kx, bottom}, Point{right - rx, bottom},
            Point{x + rx, bottom},      Point{x + rx - kx, bottom},    Point{x, bottom - ry + ky},
            Point{x, bottom - ry},      Point{x, y + ry},              Point{x, y + ry - ky},
            Point{x + rx - kx, y},      Point{x + rx, y}};
        put_verbs(first_verb, verbs);
        put_points(first_point, points);
    }
    finish_path(entry, first_verb, verb_count, first_point, point_count, box);
}

void Walker::build_ellipse(const std::uint32_t node, const Tag tag, PathEntry& entry, const float width,
                           const float height) noexcept {
    const float cx = length(node, "cx", Axis::x, 0.0F, width, height);
    const float cy = length(node, "cy", Axis::y, 0.0F, width, height);
    float rx = 0.0F;
    float ry = 0.0F;
    if (tag == Tag::circle) {
        rx = length(node, "r", Axis::diagonal, 0.0F, width, height);
        ry = rx;
    } else {
        rx = length(node, "rx", Axis::x, 0.0F, width, height);
        ry = length(node, "ry", Axis::y, 0.0F, width, height);
    }
    if (!(rx > 0.0F) || !(ry > 0.0F)) return;
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(6U, 13U, first_verb, first_point) == no_index) return;
    constexpr float kappa = 0.5522847498307936F;
    const float kx = rx * kappa;
    const float ky = ry * kappa;
    const std::array<Verb, 6> verbs{Verb::move, Verb::cubic, Verb::cubic, Verb::cubic, Verb::cubic, Verb::close};
    const std::array<Point, 13> points{
        Point{cx + rx, cy},      Point{cx + rx, cy + ky}, Point{cx + kx, cy + ry}, Point{cx, cy + ry},
        Point{cx - kx, cy + ry}, Point{cx - rx, cy + ky}, Point{cx - rx, cy},      Point{cx - rx, cy - ky},
        Point{cx - kx, cy - ry}, Point{cx, cy - ry},      Point{cx + kx, cy - ry}, Point{cx + rx, cy - ky},
        Point{cx + rx, cy}};
    put_verbs(first_verb, verbs);
    put_points(first_point, points);
    finish_path(entry, first_verb, 6U, first_point, 13U, Box{cx - rx, cy - ry, cx + rx, cy + ry});
}

void Walker::build_line(const std::uint32_t node, PathEntry& entry, const float width, const float height) noexcept {
    const Point start{length(node, "x1", Axis::x, 0.0F, width, height), length(node, "y1", Axis::y, 0.0F, width, height)};
    const Point end{length(node, "x2", Axis::x, 0.0F, width, height), length(node, "y2", Axis::y, 0.0F, width, height)};
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(2U, 2U, first_verb, first_point) == no_index) return;
    const std::array<Verb, 2> verbs{Verb::move, Verb::line};
    const std::array<Point, 2> points{start, end};
    put_verbs(first_verb, verbs);
    put_points(first_point, points);
    finish_path(entry, first_verb, 2U, first_point, 2U, box_of(points));
}

void Walker::build_poly(const std::uint32_t node, const bool closed, PathEntry& entry) noexcept {
    const std::string_view text = nodes_.attribute(node, "points");
    // Pairs up to the first error or an odd last number (SVG 1.1 F.2).
    std::size_t at = 0U;
    std::uint32_t pairs = 0U;
    while (true) {
        double x = 0.0;
        double y = 0.0;
        if (!read_number(text, at, x) || !read_number(text, at, y)) break;
        ++pairs;
    }
    if (trimmed(text.substr(at)).size() != 0U) skip(Skipped::invalid_path);
    if (pairs < 2U) return;
    const std::uint32_t verb_count = pairs + (closed ? 1U : 0U);
    std::uint32_t first_verb = 0U;
    std::uint32_t first_point = 0U;
    if (begin_path(verb_count, pairs, first_verb, first_point) == no_index) return;
    Box box{};
    at = 0U;
    for (std::uint32_t index = 0U; index < pairs; ++index) {
        double x = 0.0;
        double y = 0.0;
        (void)read_number(text, at, x);
        (void)read_number(text, at, y);
        const Point point{static_cast<float>(x), static_cast<float>(y)};
        box = union_box(box, Box{point.x, point.y, point.x, point.y});
        if (counting_) continue;
        *record_at<Point>(Table::points, first_point + index) = point;
        *record_at<Verb>(Table::verbs, first_verb + index) = index == 0U ? Verb::move : Verb::line;
    }
    if (closed && !counting_) *record_at<Verb>(Table::verbs, first_verb + pairs) = Verb::close;
    finish_path(entry, first_verb, verb_count, first_point, pairs, box);
}

void Walker::resolve_gradient(GradientEntry& entry, const float width, const float height) noexcept {
    entry.state = GradientState::none;
    const Tag kind = tables_.tags[entry.node];
    // The attributes along the href chain: the first that gives each wins.
    constexpr std::size_t attribute_total = 13U;
    constexpr std::array<std::string_view, attribute_total> names{
        "x1", "y1", "x2", "y2", "cx", "cy", "r", "fx", "fy", "fr", "gradientUnits", "gradientTransform", "spreadMethod"};
    std::array<std::string_view, attribute_total> values{};
    std::array<bool, attribute_total> found{};
    std::uint32_t stops_node = 0U;
    bool have_stops = false;
    std::uint32_t current = entry.node;
    for (std::uint32_t hop = 0U; hop < 16U && current != no_index; ++hop) {
        for (std::size_t index = 0U; index < attribute_total; ++index) {
            if (found[index]) continue;
            values[index] = nodes_.attribute(current, names[index], found[index]);
        }
        if (!have_stops) {
            for (std::uint32_t child = nodes_.first_child(current); child != 0U; child = nodes_.next_sibling(child)) {
                if (nodes_.element(child) && tables_.tags[child] == Tag::stop) {
                    have_stops = true;
                    stops_node = current;
                    break;
                }
            }
        }
        std::string_view id{};
        if (!parse_href(nodes_.href(current), id)) break;
        const std::uint32_t next = find_id(id);
        if (next == no_index || next == current || !is_gradient(tables_.tags[next])) break;
        current = next;
    }
    entry.bounding_box_units = !(found[10] && trimmed(values[10]) == "userSpaceOnUse");
    if (found[11] && !parse_transform(values[11], entry.transform)) skip(Skipped::invalid_value);
    Spread spread = Spread::pad;
    if (found[12] && trimmed(values[12]) == "reflect") spread = Spread::reflect;
    if (found[12] && trimmed(values[12]) == "repeat") spread = Spread::repeat;
    // A coordinate: a fraction of the box in bounding-box units, a length
    // of the viewport in user space.
    std::array<float, 10> numbers{0.0F, 0.0F, 1.0F, 0.0F, 0.5F, 0.5F, 0.5F, 0.5F, 0.5F, 0.0F};
    constexpr std::array<Axis, 10> axes{Axis::x, Axis::y, Axis::x, Axis::y, Axis::x,
                                        Axis::y, Axis::diagonal, Axis::x, Axis::y, Axis::diagonal};
    for (std::size_t index = 0U; index < numbers.size(); ++index) {
        if (!entry.bounding_box_units) {
            const Length fallback{numbers[index] * 100.0, Unit::percent};
            numbers[index] = resolved(fallback, axes[index], width, height);
        }
        if (!found[index]) continue;
        Length value{};
        if (!parse_length(values[index], value)) {
            skip(Skipped::invalid_value);
            continue;
        }
        if (entry.bounding_box_units) {
            numbers[index] = static_cast<float>(value.unit == Unit::percent ? value.value / 100.0 : value.value);
        } else {
            numbers[index] = resolved(value, axes[index], width, height);
        }
    }
    // The focus defaults to the centre.
    if (!found[7]) numbers[7] = numbers[4];
    if (!found[8]) numbers[8] = numbers[5];
    if (!have_stops) return;
    // The stops, cascaded from the element that holds them.
    Style holder{};
    compute_style(stops_node, Style{}, holder);
    std::array<Colour, maximum_stops> colours{};
    std::uint32_t stop_total = 0U;
    bool slotted = false;
    bool dropped = false;
    float previous = 0.0F;
    std::uint32_t last_slot = no_index;
    const std::uint32_t first_stop = counts_.of(Table::stops);
    for (std::uint32_t child = nodes_.first_child(stops_node); child != 0U; child = nodes_.next_sibling(child)) {
        if (!nodes_.element(child) || tables_.tags[child] != Tag::stop) continue;
        if (stop_total >= maximum_stops) {
            dropped = true;
            continue;
        }
        Style style{};
        compute_style(child, holder, style);
        double offset = 0.0;
        bool has_offset = false;
        const std::string_view text = nodes_.attribute(child, "offset", has_offset);
        if (has_offset && !parse_fraction(text, offset)) skip(Skipped::invalid_value);
        float clamped = static_cast<float>(offset < 0.0 ? 0.0 : (offset > 1.0 ? 1.0 : offset));
        if (clamped < previous) clamped = previous;
        previous = clamped;
        Stop stop{};
        stop.offset = clamped;
        stop.opacity = style.own.stop_opacity;
        Colour colour{};
        std::uint32_t slot = no_index;
        colour_or_slot(style.own.stop_color, style.in.color, colour, slot);
        colour.alpha = static_cast<std::uint8_t>(std::lround(static_cast<float>(colour.alpha) * stop.opacity));
        stop.colour = colour;
        stop.slot = slot;
        slotted = slotted || slot != no_index;
        last_slot = slot;
        colours[stop_total] = colour;
        if (append(Table::stops, stop) == no_index) return;
        ++stop_total;
    }
    if (dropped) skip(Skipped::stops_dropped);
    if (stop_total == 0U) return;
    const Colour last = colours[stop_total - 1U];
    // A zero-length vector or radius paints the last stop (SVG 1.1 13.2).
    const bool degenerate = kind == Tag::linear_gradient ? (numbers[0] == numbers[2] && numbers[1] == numbers[3])
                                                         : !(numbers[6] > 0.0F);
    if (degenerate) {
        entry.state = GradientState::last_stop;
        entry.last_colour = last;
        entry.last_slot = last_slot;
        return;
    }
    Gradient gradient{};
    gradient.kind = kind == Tag::linear_gradient ? GradientKind::linear : GradientKind::radial;
    gradient.spread = spread;
    const std::string_view interpolation = nodes_.attribute(entry.node, "color-interpolation");
    gradient.interpolation = trimmed(interpolation) == "linearRGB" ? Interpolation::linear_rgb : Interpolation::srgb;
    gradient.x1 = numbers[0];
    gradient.y1 = numbers[1];
    gradient.x2 = numbers[2];
    gradient.y2 = numbers[3];
    gradient.cx = numbers[4];
    gradient.cy = numbers[5];
    gradient.r = numbers[6];
    gradient.fx = numbers[7];
    gradient.fy = numbers[8];
    gradient.fr = numbers[9];
    gradient.first_stop = first_stop;
    gradient.stop_count = stop_total;
    if (!slotted) {
        const std::uint32_t sample_count = static_cast<std::uint32_t>(ramp_sample_count(stop_total));
        const std::uint32_t first_sample = reserve(Table::samples, sample_count);
        if (first_sample == no_index) return;
        gradient.first_sample = first_sample;
        gradient.sample_count = sample_count;
        if (!counting_) {
            const std::span<std::uint32_t> samples(record_at<std::uint32_t>(Table::samples, first_sample), sample_count);
            if (!sample_ramp(std::span<const Colour>(colours.data(), stop_total), gradient.interpolation, samples)) {
                fail(ReadError::internal);
                return;
            }
        }
    }
    entry.gradient = append(Table::gradients, gradient);
    if (entry.gradient != no_index) entry.state = GradientState::gradient;
}

bool Walker::paint_for(const PaintSpec& spec, const Style& style, const Box& box, const float width,
                       const float height, std::uint32_t& paint_index) noexcept {
    Paint paint{};
    PaintSpec chosen = spec;
    if (spec.kind == PaintSpecKind::url) {
        const std::uint32_t target = find_id(spec.reference);
        const Tag tag = target == no_index ? Tag::unknown : tables_.tags[target];
        if (is_gradient(tag)) {
            GradientEntry* const found = gradient_entry(target);
            if (found == nullptr) return false;
            GradientEntry& gradient = *found;
            if (gradient.state == GradientState::unresolved) resolve_gradient(gradient, width, height);
            if (error_ != ReadError::none || gradient.state == GradientState::none) return false;
            if (gradient.state == GradientState::last_stop) {
                paint.kind = gradient.last_slot != no_index ? PaintKind::slot : PaintKind::solid;
                paint.colour = gradient.last_colour;
                paint.slot = gradient.last_slot;
            } else {
                Map map = gradient.transform;
                if (gradient.bounding_box_units) {
                    const float box_width = box.right - box.left;
                    const float box_height = box.bottom - box.top;
                    // A gradient over a box with no area paints nothing.
                    if (!(box_width > 0.0F) || !(box_height > 0.0F)) return false;
                    const Map unit{box_width, 0.0F, 0.0F, box_height, box.left, box.top};
                    map = multiply(unit, gradient.transform);
                }
                paint.kind = PaintKind::gradient;
                paint.gradient = gradient.gradient;
                paint.map = map;
            }
            paint_index = append(Table::paints, paint);
            return paint_index != no_index;
        }
        if (tag == Tag::solid_color) {
            Style solid{};
            compute_style(target, Style{}, solid);
            Colour colour{};
            std::uint32_t slot = no_index;
            colour_or_slot(solid.own.solid_color, style.in.color, colour, slot);
            colour.alpha = static_cast<std::uint8_t>(std::lround(static_cast<float>(colour.alpha) *
                                                                 solid.own.solid_opacity));
            paint.kind = slot != no_index ? PaintKind::slot : PaintKind::solid;
            paint.colour = colour;
            paint.slot = slot;
            paint_index = append(Table::paints, paint);
            return paint_index != no_index;
        }
        skip(tag == Tag::pattern ? Skipped::pattern : Skipped::invalid_reference);
        // The fallback, or nothing.
        chosen.kind = spec.fallback_kind;
        chosen.colour = spec.fallback;
    }
    switch (chosen.kind) {
    case PaintSpecKind::none: return false;
    case PaintSpecKind::colour:
        paint.kind = PaintKind::solid;
        paint.colour = chosen.colour;
        break;
    case PaintSpecKind::current_colour:
        paint.kind = PaintKind::slot;
        paint.colour = style.in.color;
        paint.slot = slot_index("currentColor", style.in.color, true);
        break;
    case PaintSpecKind::variable:
        paint.kind = PaintKind::slot;
        paint.colour = fallback_colour(chosen, style.in.color);
        paint.slot = slot_index(chosen.reference, paint.colour, false);
        break;
    default: return false;
    }
    if (error_ != ReadError::none) return false;
    if (paint.kind == PaintKind::solid && paint.colour.alpha == 0U) return false;
    paint_index = append(Table::paints, paint);
    return paint_index != no_index;
}

std::uint32_t Walker::stroke_for(const Style& style, const float width, const float height) noexcept {
    Stroke stroke{};
    stroke.width = resolved(style.in.stroke_width, Axis::diagonal, width, height);
    stroke.miter_limit = style.in.miter_limit;
    stroke.cap = style.in.cap;
    stroke.join = style.in.join;
    stroke.non_scaling = style.own.non_scaling ? 1U : 0U;
    if (style.in.dash_overflow) skip(Skipped::dashes_dropped);
    stroke.dash_count = style.in.dash_count;
    for (std::size_t index = 0U; index < style.in.dash_count; ++index) {
        stroke.dashes[index] = resolved(style.in.dashes[index], Axis::diagonal, width, height);
    }
    stroke.dash_offset = resolved(style.in.dash_offset, Axis::diagonal, width, height);
    const std::uint32_t index = append(Table::strokes, stroke);
    return index;
}

std::uint32_t Walker::clip_for(const std::string_view id, const Map& map, const Box& box, const bool box_allowed,
                               const std::uint32_t level, const float width, const float height) noexcept {
    const std::uint32_t target = find_id(id);
    if (target == no_index || tables_.tags[target] != Tag::clip_path) {
        skip(Skipped::invalid_reference);
        return no_index;
    }
    if (level > 1U) {
        skip(Skipped::unsupported_clip);
        return no_index;
    }
    const bool box_units = trimmed(nodes_.attribute(target, "clipPathUnits")) == "objectBoundingBox";
    if (box_units && !box_allowed) {
        skip(Skipped::unsupported_clip);
        return no_index;
    }
    Map clip_map = multiply(map, transform_of(target, "transform"));
    if (box_units) {
        const Map unit{box.right - box.left, 0.0F, 0.0F, box.bottom - box.top, box.left, box.top};
        clip_map = multiply(clip_map, unit);
    }
    Style clip_style{};
    compute_style(target, Style{}, clip_style);
    std::uint32_t parent = no_index;
    if (!clip_style.own.clip_path.empty()) {
        parent = clip_for(clip_style.own.clip_path, map, box, box_allowed, level + 1U, width, height);
    }
    const std::uint32_t first_shape = counts_.of(Table::clip_shapes);
    std::uint32_t shape_count = 0U;
    Box clip_box_total{};
    const bool empty_box = box_units && (!(box.right > box.left) || !(box.bottom > box.top));
    for (std::uint32_t child = nodes_.first_child(target); child != 0U && !empty_box; child = nodes_.next_sibling(child)) {
        if (!nodes_.element(child) || error_ != ReadError::none) continue;
        ++visits_;
        if (visits_ > limits_.visits) {
            fail(ReadError::visits_exceeded);
            return no_index;
        }
        std::uint32_t shape = child;
        Tag tag = tables_.tags[child];
        Map shape_map = multiply(clip_map, transform_of(child, "transform"));
        Style shape_style{};
        compute_style(child, clip_style, shape_style);
        if (tag == Tag::use) {
            std::string_view reference{};
            const std::uint32_t used = parse_href(nodes_.href(child), reference) ? find_id(reference) : no_index;
            if (used == no_index || !is_shape(tables_.tags[used])) {
                skip(Skipped::invalid_reference);
                continue;
            }
            const float x = length(child, "x", Axis::x, 0.0F, width, height);
            const float y = length(child, "y", Axis::y, 0.0F, width, height);
            shape_map = multiply(multiply(shape_map, translation(x, y)), transform_of(used, "transform"));
            const Style use_style = shape_style;
            compute_style(used, use_style, shape_style);
            shape = used;
            tag = tables_.tags[used];
        }
        if (tag == Tag::text) {
            skip(Skipped::text);
            continue;
        }
        if (!is_shape(tag) || !shape_style.own.displayed || !shape_style.in.visible) continue;
        if (!shape_style.own.clip_path.empty()) skip(Skipped::unsupported_clip);
        const PathEntry* const path = path_for(shape, tag, width, height);
        if (path == nullptr) continue;
        ClipShape clip_shape{};
        clip_shape.path = (*path).path;
        clip_shape.map = map_index(shape_map);
        clip_shape.rule = shape_style.in.clip_rule;
        // Clip shapes are a contiguous run: a path or map written above lies
        // in its own table.
        if (append(Table::clip_shapes, clip_shape) == no_index) return no_index;
        clip_box_total = union_box(clip_box_total, apply(shape_map, (*path).box));
        ++shape_count;
    }
    if (error_ != ReadError::none) return no_index;
    if (counts_.of(Table::clip_shapes) != first_shape + shape_count) {
        fail(ReadError::internal);
        return no_index;
    }
    Clip clip{};
    clip.first_shape = first_shape;
    clip.shape_count = shape_count;
    clip.parent = parent;
    clip.box = clip_box_total;
    const std::uint32_t index = append(Table::clips, clip);
    return index;
}

// The mask `id` names for an element drawn through `map` whose box (in its
// own coordinates) is `box` when `box_known`: its record written, the
// content still to come (begin_mask_content, after the element). No
// record (and the element drawn unmasked) for a reference to no mask, a
// mask inside its own content, nesting past maximum_mask_nesting, or
// bounding-box content units with no box known.
PendingMask Walker::mask_for(const std::string_view id, const Map& map, const Box& box, const bool box_known,
                             const float width, const float height) noexcept {
    PendingMask pending{};
    const std::uint32_t target = find_id(id);
    if (target == no_index || tables_.tags[target] != Tag::mask) {
        skip(Skipped::invalid_reference);
        return pending;
    }
    for (std::size_t index = 0U; index < top_; ++index) {
        const WalkFrame& open = tables_.frames[index];
        if (open.kind == FrameKind::mask_content && open.mask.node == target) {
            skip(Skipped::mask);
            return pending;
        }
    }
    if (mask_depth_ >= maximum_mask_nesting) {
        skip(Skipped::mask);
        return pending;
    }
    const float box_width = box.right - box.left;
    const float box_height = box.bottom - box.top;
    const bool content_in_box = trimmed(nodes_.attribute(target, "maskContentUnits")) == "objectBoundingBox";
    if (content_in_box && !box_known) {
        skip(Skipped::mask);
        return pending;
    }
    Mask record{};
    record.mode = trimmed(nodes_.attribute(target, "mask-type")) == "alpha" ? MaskMode::alpha : MaskMode::luminance;
    // The region (SVG 1.1 14.4): maskUnits, objectBoundingBox by default,
    // -10% -10% 120% 120% of the box; in user space, of the viewport.
    const bool region_in_user_space = trimmed(nodes_.attribute(target, "maskUnits")) == "userSpaceOnUse";
    if (region_in_user_space) {
        const float x = length(target, "x", Axis::x, -0.1F * width, width, height);
        const float y = length(target, "y", Axis::y, -0.1F * height, width, height);
        const float region_width = length(target, "width", Axis::x, 1.2F * width, width, height);
        const float region_height = length(target, "height", Axis::y, 1.2F * height, width, height);
        record.region = Box{x, y, x + std::max(region_width, 0.0F), y + std::max(region_height, 0.0F)};
        record.has_region = 1U;
    } else if (box_known) {
        const float x = fraction(target, "x", -0.1F);
        const float y = fraction(target, "y", -0.1F);
        const float region_width = std::max(fraction(target, "width", 1.2F), 0.0F);
        const float region_height = std::max(fraction(target, "height", 1.2F), 0.0F);
        const bool empty = !(box_width > 0.0F) || !(box_height > 0.0F);
        record.region = empty ? Box{0.0F, 0.0F, 0.0F, 0.0F}
                              : Box{box.left + x * box_width, box.top + y * box_height,
                                    box.left + (x + region_width) * box_width,
                                    box.top + (y + region_height) * box_height};
        record.has_region = 1U;
    }
    if (record.has_region != 0U) {
        record.region_map = map_index(map);
        if (record.region_map == no_index) return pending;
    }
    pending.content_map = map;
    if (content_in_box) {
        const Map unit{box_width, 0.0F, 0.0F, box_height, box.left, box.top};
        pending.content_map = multiply(map, unit);
    }
    pending.record = append(Table::masks, record);
    pending.node = target;
    return pending;
}

// Opens a mask_content frame for `mask` above the frames: its begin_mask
// bracket, then its children are walked as any container's, into the mask
// draws table, with the style the mask element itself computes (its
// content inherits from the mask, not from the element masked).
bool Walker::begin_mask_content(const PendingMask& mask, const WalkFrame& parent) noexcept {
    if (mask.record == no_index) return true;
    const float width = parent.viewport_width;
    const float height = parent.viewport_height;
    const std::uint32_t use_depth = parent.use_depth;
    WalkFrame* const frame = push_frame();
    if (frame == nullptr) return false;
    ++mask_depth_;
    Draw bracket{};
    bracket.kind = DrawKind::begin_mask;
    bracket.mask = mask.record;
    if (append_draw(bracket) == no_index) {
        --mask_depth_;
        --top_;
        return false;
    }
    if (!counting_) (*record_at<Mask>(Table::masks, mask.record)).first_draw = counts_.of(Table::mask_draws);
    compute_style(mask.node, Style{}, (*frame).style);
    (*frame).node = mask.node;
    (*frame).next = nodes_.first_child(mask.node);
    (*frame).map = mask.content_map;
    (*frame).viewport_width = width;
    (*frame).viewport_height = height;
    (*frame).use_depth = use_depth;
    (*frame).kind = FrameKind::mask_content;
    (*frame).mask = mask;
    return true;
}

// Closes a mask_content frame: its end_mask bracket, and its record's run.
void Walker::end_mask_content(const WalkFrame& frame) noexcept {
    if (!counting_) {
        Mask& record = *record_at<Mask>(Table::masks, frame.mask.record);
        record.draw_count = counts_.of(Table::mask_draws) - record.first_draw;
    }
    Draw bracket{};
    bracket.kind = DrawKind::end_mask;
    (void)append_draw(bracket);
    if (mask_depth_ > 0U) --mask_depth_;
}

bool Walker::open_container(const std::uint32_t node, const Style& style, const Map& map, const float width,
                            const float height, const std::uint32_t first_child, WalkFrame& frame) noexcept {
    if (style.own.filtered) skip(Skipped::filter);
    if (style.own.blended) skip(Skipped::blend_mode);
    std::uint32_t clip = no_index;
    if (!style.own.clip_path.empty()) clip = clip_for(style.own.clip_path, map, Box{}, false, 0U, width, height);
    // A group's box is not known here: a mask in bounding-box content units
    // is refused, and one in bounding-box region units has no region.
    PendingMask mask{};
    if (!style.own.mask.empty()) mask = mask_for(style.own.mask, map, Box{}, false, width, height);
    if (error_ != ReadError::none) return false;
    const bool group = style.own.opacity < 1.0F || clip != no_index || mask.record != no_index;
    if (group && !open_group(style.own.opacity, clip, no_index, mask.record)) return false;
    frame.mask = mask;
    frame.node = node;
    frame.selected = selected_ == no_index || node == selected_ || mask_depth_ != 0U ||
                     (top_ > 1U && tables_.frames[top_ - 2U].selected);
    frame.next = first_child;
    frame.style = style;
    frame.map = map;
    frame.viewport_width = width;
    frame.viewport_height = height;
    frame.group_open = group;
    return true;
}

void Walker::visit_use(const std::uint32_t node, const Style& style, const Map& map) noexcept {
    const WalkFrame& parent = tables_.frames[top_ - 1U];
    std::string_view id{};
    const std::uint32_t target = parse_href(nodes_.href(node), id) ? find_id(id) : no_index;
    if (target == no_index) {
        skip(Skipped::invalid_reference);
        return;
    }
    if (parent.use_depth + 1U > limits_.use_depth) {
        fail(ReadError::use_depth_exceeded);
        return;
    }
    // A use inside what it uses, at any depth, is a cycle.
    for (std::size_t index = 0U; index < top_; ++index) {
        const WalkFrame& open = tables_.frames[index];
        if (open.node == target || open.use_target == target || target == node) {
            fail(ReadError::reference_cycle);
            return;
        }
    }
    const float x = length(node, "x", Axis::x, 0.0F, parent.viewport_width, parent.viewport_height);
    const float y = length(node, "y", Axis::y, 0.0F, parent.viewport_width, parent.viewport_height);
    const Map placed = multiply(map, translation(x, y));
    const float width = parent.viewport_width;
    const float height = parent.viewport_height;
    const std::uint32_t use_depth = parent.use_depth + 1U;
    WalkFrame* const frame = push_frame();
    if (frame == nullptr) return;
    if (!open_container(node, style, placed, width, height, target, *frame)) {
        --top_;
        return;
    }
    (*frame).kind = FrameKind::use;
    (*frame).single = true;
    (*frame).use_target = target;
    (*frame).use_depth = use_depth;
}

void Walker::visit_viewport(const std::uint32_t node, const Tag tag, const Style& style, const Map& map) noexcept {
    const WalkFrame& parent = tables_.frames[top_ - 1U];
    const float parent_width = parent.viewport_width;
    const float parent_height = parent.viewport_height;
    // A symbol or svg placed by a use takes the use's width and height.
    const std::uint32_t sizing = parent.kind == FrameKind::use ? parent.node : node;
    bool has_width = false;
    bool has_height = false;
    (void)nodes_.attribute(sizing, "width", has_width);
    (void)nodes_.attribute(sizing, "height", has_height);
    const std::uint32_t width_node = has_width ? sizing : node;
    const std::uint32_t height_node = has_height ? sizing : node;
    const float width = length(width_node, "width", Axis::x, parent_width, parent_width, parent_height);
    const float height = length(height_node, "height", Axis::y, parent_height, parent_width, parent_height);
    const float x = tag == Tag::svg ? length(node, "x", Axis::x, 0.0F, parent_width, parent_height) : 0.0F;
    const float y = tag == Tag::svg ? length(node, "y", Axis::y, 0.0F, parent_width, parent_height) : 0.0F;
    if (!(width > 0.0F) || !(height > 0.0F)) return;
    Box view_box{};
    Map placed = multiply(map, translation(x, y));
    float inner_width = width;
    float inner_height = height;
    bool has_view_box = false;
    const std::string_view view_box_text = nodes_.attribute(node, "viewBox", has_view_box);
    if (has_view_box && parse_view_box(view_box_text, view_box)) {
        Align align = Align::x_mid_y_mid;
        bool slice = false;
        bool has_aspect = false;
        const std::string_view aspect = nodes_.attribute(node, "preserveAspectRatio", has_aspect);
        if (has_aspect && !parse_aspect(aspect, align, slice)) skip(Skipped::invalid_value);
        placed = multiply(placed, viewport_map(view_box, align, slice, 0.0F, 0.0F, width, height));
        inner_width = view_box.right - view_box.left;
        inner_height = view_box.bottom - view_box.top;
    }
    WalkFrame* const frame = push_frame();
    if (frame == nullptr) return;
    if (!open_container(node, style, placed, inner_width, inner_height, nodes_.first_child(node), *frame)) {
        --top_;
        return;
    }
    (*frame).use_depth = parent.use_depth;
}

// Text nodes stay in the XML sibling walk. A tspan changes the inherited
// style without resetting the enclosing text's pen. Resolve the origin in
// user space before applying the container's transform.
void Walker::position_text(const std::uint32_t node, const WalkFrame& frame) noexcept {
    const bool root = nodes_.name(node) == "text" || nodes_.name(node) == "svg:text";
    bool absolute = root || nodes_.name(node) == "textPath" || nodes_.name(node) == "svg:textPath";
    if (root) {
        pen_ = {};
        preceding_ = false;
        space_ = false;
    }
    constexpr std::array<std::string_view, 4> keys{"x", "y", "dx", "dy"};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        bool found = false;
        const std::string_view value = nodes_.attribute(node, keys[i], found);
        if (!found) { continue; }
        Length unit{};
        const std::string_view list = trimmed(value);
        if (!parse_length(list.substr(0, list.find_first_of(", \t\r\n")), unit)) {
            skip(Skipped::invalid_value);
            continue;
        }
        if (i < 2U) { absolute = true; }
        const bool x = i % 2U == 0U;
        bool relative = false;
        const double em = frame.style.in.text.size;
        const double length = unit.unit == Unit::em ? unit.value * em :
            unit.unit == Unit::ex ? unit.value * em * 0.5 :
            resolve_length(unit, frame.viewport_width, frame.viewport_height, x ? Axis::x : Axis::y, relative);
        float& position = x ? pen_.x : pen_.y;
        position = static_cast<float>(length + (i < 2 ? 0.0 : position));
        if (i == 2 && !absolute && counting_ && chunks_) {
            tables_.advances[current_chunk_] += static_cast<float>(length);
        }
    }
    if (absolute) {
        if (chunks_ >= tables_.advances.size()) {
            fail(ReadError::visits_exceeded);
            return;
        }
        current_chunk_ = chunks_++;
        anchor_ = frame.style.in.text.anchor;
    }
}

// Coordinate lists on a single run are indexed by Unicode character,
// not by byte. The first coordinate was consumed by position_text.
// Entries are resolved once for the run and borrowed only while shaping.
bool Walker::positions(const WalkFrame& frame, TextStyle& text) noexcept {
    constexpr std::array<std::string_view, 5> keys{"x", "y", "dx", "dy", "rotate"};
    std::size_t used = 0;
    for (std::size_t axis = 0; axis < keys.size(); ++axis) {
        std::string_view values = trimmed(nodes_.attribute(frame.node, keys[axis]));
        if (values.empty()) { continue; }
        const std::size_t first = values.find_first_of(", \t\r\n");
        if (first == std::string_view::npos) {
            if (axis == 4U) {
                double angle = 0;
                if (!parse_number(values, angle) || std::abs(angle) > 360000) { return false; }
                text.rotation = static_cast<float>(angle);
            }
            continue;
        }
        if (!text.baseline.empty() || text.target_length || text.rtl ||
            nodes_.next_sibling(nodes_.first_child(frame.node)) != 0U) { return false; }
        std::size_t index = 0;
        while (!values.empty()) {
            if (index >= tables_.positions.size()) { return false; }
            if (index == used) { tables_.positions[used++] = TextPosition{}; }
            TextPosition& entry = tables_.positions[index];
            const std::size_t end = values.find_first_of(", \t\r\n");
            const std::string_view token = values.substr(0, end);
            if (axis == 4U) {
                double angle = 0;
                if (!parse_number(token, angle) || std::abs(angle) > 360000) { return false; }
                entry.rotation = static_cast<float>(angle);
                entry.rotated = true;
            } else if (index != 0) {
                Length unit{};
                if (!parse_length(token, unit)) { return false; }
                bool relative = false;
                const double length = unit.unit == Unit::em ? unit.value * text.size :
                    unit.unit == Unit::ex ? unit.value * text.size * 0.5 :
                    resolve_length(unit, frame.viewport_width, frame.viewport_height,
                                   axis % 2 == 0 ? Axis::x : Axis::y, relative);
                if (!std::isfinite(length) || std::abs(length) > 1.0e9) { return false; }
                const float value = static_cast<float>(length);
                if (axis == 0) {
                    entry.absolute_x = true;
                    entry.x = value - pen_.x;
                } else if (axis == 1) {
                    entry.absolute_y = true;
                    entry.y = value - pen_.y;
                } else if (axis == 2) {
                    entry.x += value;
                } else {
                    entry.y += value;
                }
            }
            ++index;
            if (end == std::string_view::npos) { break; }
            values = trimmed(values.substr(end));
            if (values.starts_with(',')) {
                values = trimmed(values.substr(1));
                if (values.empty()) { return false; }
            }
        }
    }
    text.positions = tables_.positions.first(used);
    return true;
}

void Walker::text_node(const std::uint32_t node, const WalkFrame& frame) noexcept {
    if (options_.text == nullptr || frame.style.in.text.size == 0.0F) { return; }
    const std::string_view raw = nodes_.text(node);
    // A use chain must not shape unbounded copies of the same input.
    if (raw.size() > limits_.input_bytes - text_bytes_) {
        fail(ReadError::input_too_large);
        return;
    }
    text_bytes_ += raw.size();
    TextStyle text = frame.style.in.text;
    if (nodes_.name(frame.node) == "textPath" || nodes_.name(frame.node) == "svg:textPath") {
        // Do not silently lay unsupported mixed path content out straight.
        if (nodes_.first_child(frame.node) != node || nodes_.next_sibling(node) != 0U) {
            skip(Skipped::text);
            return;
        }
        std::string_view id{};
        const std::uint32_t target = parse_href(nodes_.href(frame.node), id) ? find_id(id) : no_index;
        if (target != no_index && tables_.tags[target] == Tag::path) {
            text.baseline = nodes_.attribute(target, "d");
            text.baseline_map = transform_of(target, "transform");
        } else {
            text.baseline = nodes_.attribute(frame.node, "path");
        }
        if (text.baseline.empty()) {
            skip(Skipped::invalid_reference);
            skip(Skipped::text);
            return;
        }
        if (text.baseline.size() > limits_.input_bytes - text_bytes_) {
            fail(ReadError::input_too_large);
            return;
        }
        text_bytes_ += text.baseline.size();
        Length offset{};
        const std::string_view start = nodes_.attribute(frame.node, "startOffset");
        if (!start.empty() && !parse_length(start, offset)) { skip(Skipped::invalid_value); }
        text.offset_fraction = offset.unit == Unit::percent;
        text.start_offset = text.offset_fraction ? static_cast<float>(offset.value / 100.0) :
            length(frame.node, "startOffset", Axis::x, 0, frame.viewport_width, frame.viewport_height);
    }
    bool sized = false;
    (void)nodes_.attribute(frame.node, "textLength", sized);
    if (sized && nodes_.first_child(frame.node) == node && nodes_.next_sibling(node) == 0U) {
        text.target_length = length(frame.node, "textLength", Axis::x, 0, frame.viewport_width, frame.viewport_height);
        text.stretch = nodes_.attribute(frame.node, "lengthAdjust") == "spacingAndGlyphs";
    } else if (sized) {
        skip(Skipped::invalid_value);
    }
    if (!positions(frame, text)) {
        skip(Skipped::invalid_value);
        skip(Skipped::text);
        return;
    }
    std::string_view value = raw;
    if (!text.preserve) {
        value = trimmed(raw);
        if (value.empty()) {
            space_ = preceding_ && (!raw.empty() || space_);
            return;
        }
        text.leading_space = preceding_ && (space_ || value.data() != raw.data());
        space_ = value.data() + value.size() != raw.data() + raw.size();
    } else {
        space_ = false;
    }
    preceding_ = true;
    TextOutline outline{};
    if (!(*options_.text).outline(value, text, outline) || !std::isfinite(outline.advance)) {
        skip(Skipped::text);
        return;
    }
    // An anchored chunk can span several styled runs. The count walk
    // accumulates its advance, including following tspans. Apply one
    // common translation to the whole chunk on the writing walk.
    if (chunks_ == 0) { skip(Skipped::text); return; }
    float& width = tables_.advances[current_chunk_];
    if (counting_) { width += outline.advance; }
    const float shift = counting_ ? 0.0F : width * anchor_;
    const float x = text.rtl ? pen_.x - outline.advance + shift : pen_.x - shift;
    pen_.x += text.rtl ? -outline.advance : outline.advance;
    if (!frame.selected || !frame.style.in.visible || outline.verbs.empty()) { return; }
    if (outline.verbs.size() > limits_.verbs || outline.points.size() > limits_.points) {
        fail(outline.verbs.size() > limits_.verbs ? ReadError::verbs_exceeded : ReadError::points_exceeded);
        return;
    }
    const std::uint32_t verbs = static_cast<std::uint32_t>(outline.verbs.size());
    const std::uint32_t points = static_cast<std::uint32_t>(outline.points.size());
    const std::uint32_t first = reserve(Table::verbs, verbs);
    const std::uint32_t start = reserve(Table::points, points);
    if (error_ != ReadError::none) { return; }
    put_verbs(first, outline.verbs);
    put_points(start, outline.points);
    PathEntry path{};
    finish_path(path, first, verbs, start, points, box_of(outline.points));
    // The enclosing container has already applied opacity, clip and mask.
    Style run = inherit_from(frame.style);
    run.own.non_scaling = frame.style.own.non_scaling;
    const Map placed = text.baseline.empty() ? multiply(frame.map, translation(x, pen_.y)) : frame.map;
    // The writing walk can translate a run onto an adjacent run's map.
    // Keep the count deterministic even when their maps become identical.
    have_last_map_ = false;
    draw_shape(frame.node, Tag::text, run, placed, &path);
    have_last_map_ = false;
}

void Walker::draw_shape(const std::uint32_t node, const Tag tag, const Style& style, const Map& map,
                        const PathEntry* const text_path) noexcept {
    if (!style.in.visible) return;
    if (style.own.markers) skip(Skipped::marker);
    if (style.own.filtered) skip(Skipped::filter);
    if (style.own.blended) skip(Skipped::blend_mode);
    const WalkFrame& parent = tables_.frames[top_ - 1U];
    const float width = parent.viewport_width;
    const float height = parent.viewport_height;
    const PathEntry* const path = text_path ? text_path : path_for(node, tag, width, height);
    if (path == nullptr) return;
    const bool fill_on = tag != Tag::line && style.in.fill.kind != PaintSpecKind::none && style.in.fill_opacity > 0.0F;
    const float stroke_width = resolved(style.in.stroke_width, Axis::diagonal, width, height);
    const bool stroke_on = style.in.stroke.kind != PaintSpecKind::none && stroke_width > 0.0F &&
                           style.in.stroke_opacity > 0.0F;
    if ((!fill_on && !stroke_on) || !(style.own.opacity > 0.0F)) return;
    const Box path_box = (*path).box;
    const std::uint32_t path_index = (*path).path;
    std::uint32_t clip = no_index;
    if (!style.own.clip_path.empty()) clip = clip_for(style.own.clip_path, map, path_box, true, 0U, width, height);
    PendingMask mask{};
    if (!style.own.mask.empty()) mask = mask_for(style.own.mask, map, path_box, true, width, height);
    const std::uint32_t map_at = map_index(map);
    const std::uint32_t label = label_for(node);
    if (error_ != ReadError::none) return;
    float opacity = style.own.opacity;
    // A mask weights the shape's layer: the shape is drawn in a group.
    const bool group = (opacity < 1.0F && fill_on && stroke_on) || mask.record != no_index;
    if (group) {
        if (!open_group(opacity, clip, label, mask.record)) return;
        opacity = 1.0F;
        clip = no_index;
    }
    const Box user_box = apply(map, path_box);
    if (fill_on) {
        std::uint32_t paint = no_index;
        if (paint_for(style.in.fill, style, path_box, width, height, paint)) {
            Draw draw{};
            draw.kind = DrawKind::fill;
            draw.rule = style.in.fill_rule;
            draw.path = path_index;
            draw.paint = paint;
            draw.map = map_at;
            draw.clip = clip;
            draw.label = label;
            draw.opacity = opacity * style.in.fill_opacity;
            draw.box = user_box;
            (void)append_draw(draw);
        }
    }
    if (stroke_on && error_ == ReadError::none) {
        std::uint32_t paint = no_index;
        if (paint_for(style.in.stroke, style, path_box, width, height, paint)) {
            Draw draw{};
            draw.kind = DrawKind::stroke;
            draw.path = path_index;
            draw.paint = paint;
            draw.stroke = stroke_for(style, width, height);
            draw.map = map_at;
            draw.clip = clip;
            draw.label = label;
            draw.opacity = opacity * style.in.stroke_opacity;
            float reach = stroke_width * 0.5F * (style.in.join == LineJoin::miter ? style.in.miter_limit : 1.5F);
            reach = style.own.non_scaling ? reach : reach * map_scale(map);
            draw.box = widened(user_box, reach);
            (void)append_draw(draw);
        }
    }
    if (group) close_group();
    if (mask.record != no_index && error_ == ReadError::none) {
        static_cast<void>(begin_mask_content(mask, parent));
    }
}

void Walker::visit(const std::uint32_t node) noexcept {
    WalkFrame& parent = tables_.frames[top_ - 1U];
    if (!nodes_.element(node)) {
        if (parent.text_content) { text_node(node, parent); }
        return;
    }
    const Tag tag = tables_.tags[node];
    // Outside a selection, beside it: not walked. Text content (the pen's
    // advance) and a switch's children (which child is taken) are walked
    // as the whole document walks them.
    if (selected_ != no_index && !parent.selected && mask_depth_ == 0U && !parent.text_content &&
        !parent.switch_group && !leads_to_selection(node, tag)) {
        return;
    }
    ++visits_;
    if (visits_ > limits_.visits) {
        fail(ReadError::visits_exceeded);
        return;
    }
    switch (tag) {
    case Tag::defs:
    case Tag::linear_gradient:
    case Tag::radial_gradient:
    case Tag::stop:
    case Tag::clip_path:
    case Tag::solid_color:
    case Tag::style:
    case Tag::quiet:
    case Tag::text_node: return;
    case Tag::symbol:
        if (parent.kind != FrameKind::use) return;
        break;
    case Tag::text:
        if (!options_.text || (nodes_.name(node) != "text" && nodes_.name(node) != "svg:text" &&
            !(parent.text_content && (nodes_.name(node) == "tspan" || nodes_.name(node) == "svg:tspan" ||
                                      nodes_.name(node) == "textPath" || nodes_.name(node) == "svg:textPath")))) {
            skip(Skipped::text);
            return;
        }
        break;
    case Tag::image: skip(Skipped::image); return;
    case Tag::pattern:
    case Tag::marker:
    case Tag::mask:
    case Tag::filter: return;
    case Tag::foreign_object: skip(Skipped::foreign_object); return;
    case Tag::animation: skip(Skipped::animation); return;
    case Tag::script: skip(Skipped::script); return;
    case Tag::unknown: skip(Skipped::unknown_element); return;
    default: break;
    }
    if (parent.switch_group) {
        // The first child whose conditions hold; requiredExtensions name
        // nothing this reader has.
        bool has_extensions = false;
        const std::string_view extensions = nodes_.attribute(node, "requiredExtensions", has_extensions);
        if (has_extensions && !trimmed(extensions).empty()) return;
        parent.switch_taken = true;
    }
    Style style{};
    compute_style(node, parent.style, style);
    if (!style.own.displayed) return;
    const Map map = tag == Tag::svg || tag == Tag::symbol ? parent.map
                                                         : multiply(parent.map, transform_of(node, "transform"));
    switch (tag) {
    case Tag::text:
    case Tag::g:
    case Tag::anchor:
    case Tag::switch_group: {
        const float width = parent.viewport_width;
        const float height = parent.viewport_height;
        const std::uint32_t use_depth = parent.use_depth;
        WalkFrame* const frame = push_frame();
        if (frame == nullptr) return;
        if (!open_container(node, style, map, width, height, nodes_.first_child(node), *frame)) {
            --top_;
            return;
        }
        (*frame).text_content = tag == Tag::text || (tag == Tag::anchor && parent.text_content);
        if (tag == Tag::text) { position_text(node, *frame); }
        (*frame).switch_group = tag == Tag::switch_group;
        (*frame).use_depth = use_depth;
        return;
    }
    case Tag::svg:
    case Tag::symbol: visit_viewport(node, tag, style, map); return;
    case Tag::use: visit_use(node, style, map); return;
    default: break;
    }
    if (is_shape(tag) && (parent.selected || node == selected_ || mask_depth_ != 0U)) {
        draw_shape(node, tag, style, map);
    }
}

bool Walker::read_root() noexcept {
    const std::uint32_t root = 0U;
    WalkFrame* const frame = push_frame();
    if (frame == nullptr) return false;
    Style style{};
    compute_style(root, Style{}, style);
    bool has_view_box = false;
    const std::string_view view_box_text = nodes_.attribute(root, "viewBox", has_view_box);
    Box view_box{};
    if (has_view_box && parse_view_box(view_box_text, view_box)) {
        frame_.has_view_box = 1U;
        frame_.view_box = view_box;
    } else if (has_view_box) {
        skip(Skipped::invalid_value);
    }
    Align align = Align::x_mid_y_mid;
    bool slice = false;
    bool has_aspect = false;
    const std::string_view aspect = nodes_.attribute(root, "preserveAspectRatio", has_aspect);
    if (has_aspect && !parse_aspect(aspect, align, slice)) skip(Skipped::invalid_value);
    frame_.align = align;
    frame_.slice = slice ? 1U : 0U;
    const float box_width = frame_.has_view_box != 0U ? view_box.right - view_box.left : 100.0F;
    const float box_height = frame_.has_view_box != 0U ? view_box.bottom - view_box.top : 100.0F;
    // The intrinsic size: width and height in absolute units; a
    // percentage or nothing takes the viewBox's size.
    float width = box_width;
    float height = box_height;
    Length length_value{};
    bool has_width = false;
    bool has_height = false;
    const std::string_view width_text = nodes_.attribute(root, "width", has_width);
    const std::string_view height_text = nodes_.attribute(root, "height", has_height);
    if (has_width && parse_length(width_text, length_value) && length_value.unit != Unit::percent) {
        width = resolved(length_value, Axis::x, box_width, box_height);
    }
    if (has_height && parse_length(height_text, length_value) && length_value.unit != Unit::percent) {
        height = resolved(length_value, Axis::y, box_width, box_height);
    }
    frame_.width = width > 0.0F ? width : 0.0F;
    frame_.height = height > 0.0F ? height : 0.0F;
    const float viewport_width = frame_.has_view_box != 0U ? box_width : frame_.width;
    const float viewport_height = frame_.has_view_box != 0U ? box_height : frame_.height;
    if (!open_container(root, style, Map{}, viewport_width, viewport_height, nodes_.first_child(root), *frame)) {
        --top_;
        return false;
    }
    return true;
}

ReadError Walker::run() noexcept {
    if (!options_.element.empty()) {
        selected_ = options_.element.front() == '/' ? find_path(options_.element) : find_id(options_.element);
        if (selected_ == no_index) { return ReadError::missing_element; }
    }
    for (PathEntry& entry : tables_.paths) {
        entry.done = false;
        entry.path = no_index;
        entry.box = Box{};
    }
    for (GradientEntry& entry : tables_.gradients) {
        const std::uint32_t node = entry.node;
        entry = GradientEntry{};
        entry.node = node;
    }
    if (!read_root()) return error_ == ReadError::none ? ReadError::internal : error_;
    while (top_ > 0U && error_ == ReadError::none) {
        WalkFrame& frame = tables_.frames[top_ - 1U];
        if (frame.next == 0U || (frame.switch_group && frame.switch_taken)) {
            if (frame.group_open) close_group();
            if (frame.kind == FrameKind::mask_content) end_mask_content(frame);
            // A container's mask: its content after the container closes,
            // as a frame of its own above the container's parent.
            const PendingMask mask = frame.kind == FrameKind::mask_content ? PendingMask{} : frame.mask;
            const WalkFrame closed = frame;
            --top_;
            if (mask.record != no_index) static_cast<void>(begin_mask_content(mask, closed));
            continue;
        }
        const std::uint32_t child = frame.next;
        frame.next = frame.single ? 0U : nodes_.next_sibling(child);
        visit(child);
    }
    return error_;
}

} // namespace detail

namespace {

using detail::Census;
using detail::GradientEntry;
using detail::IdEntry;
using detail::PathEntry;
using detail::ReaderTables;
using detail::Rule;
using detail::Tag;

ReadFailure failure_of(const ReadError error) noexcept {
    ReadFailure failure{};
    failure.error = error;
    return failure;
}

bool aligned(const std::span<std::byte> block) noexcept {
    const bool result = (reinterpret_cast<std::uintptr_t>(block.data()) % reader_block_alignment) == 0U;
    return result;
}

// What the work block holds for this document.
Census census_of(const stxlib::xml::Document& document, const Limits& limits, Diagnostics& diagnostics) noexcept {
    const detail::Nodes nodes(document);
    Census census{};
    census.nodes = nodes.node_count();
    bool expands = false;
    for (std::uint32_t node = 0U; node < census.nodes; ++node) {
        if (!nodes.element(node)) continue;
        bool has_id = false;
        (void)nodes.attribute(node, "id", has_id);
        if (has_id) ++census.ids;
        const Tag tag = detail::classify(nodes.name(node));
        if (tag == Tag::use || tag == Tag::mask) { expands = true; }
        if (tag == Tag::text) {
            ++census.chunks;
            constexpr std::array<std::string_view, 5> keys{"x", "y", "dx", "dy", "rotate"};
            for (const std::string_view key : keys) {
                const std::string_view list = detail::trimmed(nodes.attribute(node, key));
                if (list.find_first_of(", \t\r\n") != std::string_view::npos) {
                    // At least one byte per value, one separator between.
                    const std::size_t bound = std::min<std::size_t>(65536, list.size() / 2 + 1);
                    census.positions = std::max(census.positions, bound);
                }
            }
        }
        if (detail::is_shape(tag)) { ++census.shapes; }
        if (detail::is_gradient(tag)) ++census.gradients;
        if (tag == Tag::path) {
            const std::string_view text = nodes.attribute(node, "d");
            const stxlib::path_data::Result measured =
                stxlib::path_data::measure(stxlib::View<char>(text.data(), text.size()));
            if (measured.verb_count > census.path_verbs) census.path_verbs = measured.verb_count;
            if (measured.point_count > census.path_points) census.path_points = measured.point_count;
        }
        if (tag == Tag::style) {
            for (std::uint32_t child = nodes.first_child(node); child != 0U; child = nodes.next_sibling(child)) {
                if (!nodes.element(child)) detail::read_rules(nodes.text(child), std::span<Rule>(), census.rules,
                                                              diagnostics);
            }
        }
    }
    const std::size_t frames = static_cast<std::size_t>(limits.depth) * (static_cast<std::size_t>(limits.use_depth) + 1U);
    // Twice the walk's own depth: room for masks' content frames.
    census.frames = (frames < 2048U ? frames * 2U : 4096U) + 2U;
    // Without a use or mask the live frames are a single XML ancestor
    // chain. Even a tiny icon used to initialize thousands of frames.
    if (expands && census.chunks) {
        census.chunks = std::min(limits.visits, limits.draws);
    }
    if (!expands) {
        census.frames = std::min(census.frames, std::min<std::size_t>(census.nodes, limits.depth) + 2U);
    }
    return census;
}

struct WorkLayout final {
    std::size_t tables{0U};
    std::size_t tags{0U};
    std::size_t advances{};
    std::size_t positions{};
    std::size_t ids{0U};
    std::size_t rules{0U};
    std::size_t paths{0U};
    std::size_t gradients{0U};
    std::size_t frames{0U};
    std::size_t verbs{0U};
    std::size_t points{0U};
    std::size_t total{0U};
};

WorkLayout layout_of(const Census& census) noexcept {
    WorkLayout layout{};
    std::size_t at = 0U;
    layout.tables = at;
    at += detail::rounded16(sizeof(ReaderTables));
    layout.positions = at;
    at += detail::rounded16(census.positions * sizeof(TextPosition));
    layout.advances = at;
    at += detail::rounded16(census.chunks * sizeof(float));
    layout.tags = at;
    at += detail::rounded16(census.nodes * sizeof(Tag));
    layout.ids = at;
    at += detail::rounded16(census.ids * sizeof(IdEntry));
    layout.rules = at;
    at += detail::rounded16(census.rules * sizeof(Rule));
    layout.paths = at;
    at += detail::rounded16(census.shapes * sizeof(PathEntry));
    layout.gradients = at;
    at += detail::rounded16(census.gradients * sizeof(GradientEntry));
    layout.frames = at;
    at += detail::rounded16(census.frames * sizeof(detail::FrameSlot));
    layout.verbs = at;
    at += detail::rounded16(census.path_verbs * sizeof(stxlib::path_data::Verb));
    layout.points = at;
    at += detail::rounded16(census.path_points * sizeof(stxlib::path_data::Point));
    layout.total = at;
    return layout;
}

template <typename Record>
std::span<Record> carve(const std::span<std::byte> block, const std::size_t offset, const std::size_t count) noexcept {
    Record* const first = reinterpret_cast<Record*>(block.data() + offset);
    for (std::size_t index = 0U; index < count; ++index) new (first + index) Record{};
    const std::span<Record> records(first, count);
    return records;
}

} // namespace

std::string_view read_error_name(const ReadError error) noexcept {
    constexpr std::array<std::string_view, 21> names{
        "none",          "invalid_limits",     "input_too_large",   "xml",           "not_svg",
        "depth_exceeded", "draws_exceeded",    "verbs_exceeded",    "points_exceeded", "gradients_exceeded",
        "slots_exceeded", "use_depth_exceeded", "reference_cycle",  "css_rules_exceeded", "names_exceeded",
        "visits_exceeded", "block_too_small",  "misuse",            "out_of_memory", "internal", "missing_element"};
    const std::size_t index = static_cast<std::size_t>(error);
    const std::string_view name = index < names.size() ? names[index] : std::string_view("unknown");
    return name;
}

Reader::~Reader() {
    if (document_ != nullptr) (*document_).~Document();
    if (storage_ != nullptr) (*storage_).~Storage();
}

std::size_t Reader::xml_block_bytes(const std::span<const char> svg, const Limits& limits) noexcept {
    if (!detail::valid_limits(limits) || svg.size() > limits.input_bytes) return 0U;
    const stxlib::xml::Limits xml_limits = detail::xml_limits(svg.size(), limits);
    const stxlib::xml::StorageLimits storage_limits = detail::drawing_storage(xml_limits);
    const std::size_t storage = stxlib::xml::storage_bytes(storage_limits);
    if (storage == 0U) return 0U;
    const std::size_t total = detail::rounded16(sizeof(stxlib::xml::Storage)) +
                              detail::rounded16(sizeof(stxlib::xml::Document)) + storage;
    return total;
}

ReadFailure Reader::parse(const std::span<const char> svg, const Limits& limits,
                          const std::span<std::byte> xml_block) noexcept {
    if (stage_ != Stage::fresh) return failure_of(ReadError::misuse);
    stage_ = Stage::failed;
    if (!detail::valid_limits(limits)) return failure_of(ReadError::invalid_limits);
    if (svg.size() > limits.input_bytes) return failure_of(ReadError::input_too_large);
    const std::size_t needed = xml_block_bytes(svg, limits);
    if (needed == 0U || xml_block.size() < needed || !aligned(xml_block)) return failure_of(ReadError::block_too_small);
    limits_ = limits;
    const std::size_t storage_at = 0U;
    const std::size_t document_at = detail::rounded16(sizeof(stxlib::xml::Storage));
    const std::size_t tables_at = document_at + detail::rounded16(sizeof(stxlib::xml::Document));
    storage_ = new (xml_block.data() + storage_at) stxlib::xml::Storage();
    const stxlib::xml::Limits xml_limits = detail::xml_limits(svg.size(), limits);
    const stxlib::xml::StorageLimits storage_limits = detail::drawing_storage(xml_limits);
    const stxlib::xml::SetUp set_up =
        (*storage_).set_up(xml_block.data() + tables_at, xml_block.size() - tables_at, storage_limits);
    if (set_up != stxlib::xml::SetUp::accepted) return failure_of(ReadError::block_too_small);
    stxlib::xml::ReadResult result =
        (*storage_).read(stxlib::View<char>(svg.data(), svg.size()), xml_limits, stxlib::xml::ReadMode::lenient);
    if (!result.succeeded()) {
        ReadFailure failure = failure_of(ReadError::xml);
        const stxlib::xml::ReadFailure* const error = result.error();
        if (error != nullptr) {
            failure.xml_error = static_cast<std::uint8_t>((*error).error);
            failure.line = (*error).position.line;
            failure.column = (*error).position.column;
        }
        return failure;
    }
    stxlib::xml::Document* const read = result.document();
    document_ = new (xml_block.data() + document_at) stxlib::xml::Document(static_cast<stxlib::xml::Document&&>(*read));
    const detail::Nodes nodes(*document_);
    if (!(*document_).has_root() || detail::classify(nodes.name(0U)) != Tag::svg) return failure_of(ReadError::not_svg);
    Diagnostics ignored{};
    const Census census = census_of(*document_, limits, ignored);
    if (census.rules > limits.css_rules) return failure_of(ReadError::css_rules_exceeded);
    census_ = census;
    work_bytes_ = layout_of(census).total;
    stage_ = Stage::parsed;
    return failure_of(ReadError::none);
}

std::size_t Reader::work_bytes() const noexcept {
    const std::size_t bytes = stage_ == Stage::parsed ? work_bytes_ : 0U;
    return bytes;
}

ReadFailure Reader::inspect(const std::span<std::byte> work_block) noexcept {
    if (stage_ != Stage::parsed) return failure_of(ReadError::misuse);
    stage_ = Stage::failed;
    if (work_block.size() < work_bytes_ || !aligned(work_block)) return failure_of(ReadError::block_too_small);
    const Census& census = census_;
    const WorkLayout layout = layout_of(census);
    if (layout.total != work_bytes_) return failure_of(ReadError::internal);
    tables_ = new (work_block.data() + layout.tables) ReaderTables();
    ReaderTables& tables = *tables_;
    tables.positions = carve<TextPosition>(work_block, layout.positions, census.positions);
    tables.advances = carve<float>(work_block, layout.advances, census.chunks);
    tables.tags = carve<Tag>(work_block, layout.tags, census.nodes);
    tables.ids = carve<IdEntry>(work_block, layout.ids, census.ids);
    tables.rules = carve<Rule>(work_block, layout.rules, census.rules);
    tables.paths = carve<PathEntry>(work_block, layout.paths, census.shapes);
    tables.gradients = carve<GradientEntry>(work_block, layout.gradients, census.gradients);
    tables.frames.slots = carve<detail::FrameSlot>(work_block, layout.frames, census.frames);
    tables.scratch_verbs = carve<stxlib::path_data::Verb>(work_block, layout.verbs, census.path_verbs);
    tables.scratch_points = carve<stxlib::path_data::Point>(work_block, layout.points, census.path_points);
    const detail::Nodes nodes(*document_);
    std::size_t ids = 0U;
    std::size_t shapes = 0U;
    std::size_t gradients = 0U;
    std::size_t rules = 0U;
    for (std::uint32_t node = 0U; node < census.nodes; ++node) {
        if (!nodes.element(node)) {
            tables.tags[node] = Tag::text_node;
            continue;
        }
        const Tag tag = detail::classify(nodes.name(node));
        tables.tags[node] = tag;
        bool has_id = false;
        const std::string_view id = nodes.attribute(node, "id", has_id);
        if (has_id && ids < tables.ids.size()) {
            tables.ids[ids] = IdEntry{id, node};
            ++ids;
        }
        if (detail::is_shape(tag) && shapes < tables.paths.size()) {
            tables.paths[shapes].node = node;
            ++shapes;
        }
        if (detail::is_gradient(tag) && gradients < tables.gradients.size()) {
            tables.gradients[gradients].node = node;
            ++gradients;
        }
        if (tag == Tag::style) {
            for (std::uint32_t child = nodes.first_child(node); child != 0U; child = nodes.next_sibling(child)) {
                if (!nodes.element(child)) detail::read_rules(nodes.text(child), tables.rules, rules,
                                                              tables.rule_diagnostics);
            }
        }
    }
    std::sort(tables.ids.begin(), tables.ids.end(), detail::IdOrder{});
    detail::sort_rules(tables.rules);
    detail::Walker walker(*document_, tables, limits_, true, std::span<std::byte>(), Counts{}, options_);
    const ReadError error = walker.run();
    if (error != ReadError::none) return failure_of(error);
    counts_ = walker.counts();
    if (stx_svg::drawing_bytes(counts_) == 0U) return failure_of(ReadError::draws_exceeded);
    stage_ = Stage::inspected;
    return failure_of(ReadError::none);
}

std::size_t Reader::drawing_bytes() const noexcept {
    const std::size_t bytes = stage_ == Stage::inspected ? stx_svg::drawing_bytes(counts_) : 0U;
    return bytes;
}

ReadFailure Reader::write(const std::span<std::byte> drawing_block) noexcept {
    if (stage_ != Stage::inspected) return failure_of(ReadError::misuse);
    stage_ = Stage::failed;
    const std::size_t bytes = stx_svg::drawing_bytes(counts_);
    if (drawing_block.size() < bytes || (reinterpret_cast<std::uintptr_t>(drawing_block.data()) % block_alignment) != 0U) {
        return failure_of(ReadError::block_too_small);
    }
    std::memset(drawing_block.data(), 0, bytes);
    detail::Walker walker(*document_, *tables_, limits_, false, drawing_block.first(bytes), counts_, options_);
    const ReadError error = walker.run();
    if (error != ReadError::none) return failure_of(error);
    for (std::size_t index = 0U; index < table_count; ++index) {
        if (walker.counts().entries[index] != counts_.entries[index]) return failure_of(ReadError::internal);
    }
    DrawingHeader header{};
    header.bytes = static_cast<std::uint32_t>(bytes);
    for (std::size_t index = 0U; index < table_count; ++index) {
        header.tables[index].offset = static_cast<std::uint32_t>(walker.offset(index));
        header.tables[index].count = counts_.entries[index];
    }
    header.frame = walker.frame();
    header.diagnostics = walker.diagnostics();
    // The style sheets' skips, read once by inspect (saturating, as count_skipped).
    for (std::size_t index = 0U; index < header.diagnostics.counts.size(); ++index) {
        const std::uint64_t sum = static_cast<std::uint64_t>(header.diagnostics.counts[index]) +
                                  (*tables_).rule_diagnostics.counts[index];
        header.diagnostics.counts[index] = sum > 0xFFFFFFFFU ? 0xFFFFFFFFU : static_cast<std::uint32_t>(sum);
    }
    std::memcpy(drawing_block.data(), &header, sizeof(header));
    stage_ = Stage::written;
    return failure_of(ReadError::none);
}

OwnedDrawing OwnedDrawing::adopt(const std::span<const std::byte> bytes, OpenError& error) {
    OwnedDrawing owned{};
    const std::size_t chunks = (bytes.size() + reader_block_alignment - 1U) / reader_block_alignment;
    owned.block_.reset(new (std::nothrow) Chunk[chunks == 0U ? 1U : chunks]);
    if (owned.block_ == nullptr) {
        error = OpenError::truncated;
        owned.failure_.error = ReadError::out_of_memory;
        return owned;
    }
    std::byte* const target = reinterpret_cast<std::byte*>(owned.block_.get());
    if (!bytes.empty()) std::memcpy(target, bytes.data(), bytes.size());
    owned.drawing_ = Drawing::open(std::span<const std::byte>(target, bytes.size()), error);
    if (error != OpenError::none) owned.failure_.error = ReadError::internal;
    return owned;
}

namespace {

struct Chunk16 final {
    alignas(reader_block_alignment) std::byte bytes[reader_block_alignment];
};

std::unique_ptr<Chunk16[]> allocate_block(const std::size_t bytes) noexcept {
    const std::size_t chunks = (bytes + reader_block_alignment - 1U) / reader_block_alignment;
    std::unique_ptr<Chunk16[]> block(new (std::nothrow) Chunk16[chunks == 0U ? 1U : chunks]);
    return block;
}

std::span<std::byte> bytes_of(const std::unique_ptr<Chunk16[]>& block, const std::size_t bytes) noexcept {
    const std::span<std::byte> span(reinterpret_cast<std::byte*>(block.get()), bytes);
    return span;
}

} // namespace

OwnedDrawing read_drawing(const std::span<const char> svg, const Limits& limits) {
    return read_drawing(svg, limits, ReadOptions{});
}

OwnedDrawing read_drawing(const std::span<const char> svg, const Limits& limits, const ReadOptions options) {
    OwnedDrawing owned{};
    // The blocks are declared before the reader that builds into them, so
    // they outlive it: ~Reader ends the document and storage it placed in
    // the XML block (locals end in reverse order of declaration).
    std::unique_ptr<Chunk16[]> xml_block{};
    std::unique_ptr<Chunk16[]> work_block{};
    Reader reader(options);
    const std::size_t xml_bytes = Reader::xml_block_bytes(svg, limits);
    if (xml_bytes == 0U) {
        owned.failure_.error = detail::valid_limits(limits) ? ReadError::input_too_large : ReadError::invalid_limits;
        return owned;
    }
    xml_block = allocate_block(xml_bytes);
    if (xml_block == nullptr) {
        owned.failure_.error = ReadError::out_of_memory;
        return owned;
    }
    owned.failure_ = reader.parse(svg, limits, bytes_of(xml_block, xml_bytes));
    if (!owned.succeeded()) return owned;
    const std::size_t work_bytes = reader.work_bytes();
    work_block = allocate_block(work_bytes);
    if (work_block == nullptr) {
        owned.failure_.error = ReadError::out_of_memory;
        return owned;
    }
    owned.failure_ = reader.inspect(bytes_of(work_block, work_bytes));
    if (!owned.succeeded()) return owned;
    const std::size_t drawing_bytes = reader.drawing_bytes();
    const std::size_t chunks = (drawing_bytes + reader_block_alignment - 1U) / reader_block_alignment;
    owned.block_.reset(new (std::nothrow) OwnedDrawing::Chunk[chunks]);
    if (owned.block_ == nullptr) {
        owned.failure_.error = ReadError::out_of_memory;
        return owned;
    }
    const std::span<std::byte> drawing_block(reinterpret_cast<std::byte*>(owned.block_.get()), drawing_bytes);
    owned.failure_ = reader.write(drawing_block);
    if (!owned.succeeded()) return owned;
    OpenError error = OpenError::none;
    owned.drawing_ = Drawing::open(drawing_block, error);
    if (error != OpenError::none) owned.failure_.error = ReadError::internal;
    return owned;
}

} // namespace stx_svg
