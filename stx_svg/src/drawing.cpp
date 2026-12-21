// stx_svg::Drawing (include/stx_svg/drawing.hpp): the block's layout, its
// validation, and the small geometry and colour helpers a consumer shares
// with the reader.

#include "stx_svg/drawing.hpp"

#include "stxlib/math.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace stx_svg {

// The canonical layout. Drawing::open accepts a block laid out as the
// reader writes it, and only that, so that every walk of an accepted block
// is bounded by the block's size:
// - paths: path k's verbs and points begin where path k-1's end, and the
//   paths together are the whole of both tables (runs disjoint and in
//   order; valid_geometry checks it in one pass);
// - masks: only a group or a mask bracket names a mask; a table's groups
//   name masks in increasing record order (no two share one); and a group
//   inside the mask draws names a mask whose content begins after the
//   group (valid_draw_run). Mask uses are then acyclic and single: a
//   mask's content plays at most once per level of nesting.

namespace {

constexpr std::array<std::size_t, table_count> record_bytes{
    sizeof(Verb),  sizeof(Point),     sizeof(Path),     sizeof(Map),       sizeof(Paint),
    sizeof(Stroke), sizeof(Draw),     sizeof(Gradient), sizeof(Stop),      sizeof(std::uint32_t),
    sizeof(Clip),  sizeof(ClipShape), sizeof(Slot),     sizeof(Label),     sizeof(char),
    sizeof(Mask),  sizeof(Draw)};

constexpr std::size_t maximum_block_bytes = 0xFFFFFFFFU;

std::size_t rounded_up(const std::size_t bytes) noexcept {
    const std::size_t rounded = (bytes + (block_alignment - 1U)) & ~(block_alignment - 1U);
    return rounded;
}

bool finite(const float value) noexcept {
    const bool result = std::isfinite(value);
    return result;
}

bool finite_map(const Map& map) noexcept {
    const bool result = finite(map.a) && finite(map.b) && finite(map.c) && finite(map.d) && finite(map.e) &&
                        finite(map.f);
    return result;
}

bool finite_box(const Box& box) noexcept {
    const bool result = finite(box.left) && finite(box.top) && finite(box.right) && finite(box.bottom);
    return result;
}

bool unit_interval(const float value) noexcept {
    const bool result = finite(value) && value >= 0.0F && value <= 1.0F;
    return result;
}

bool in_range(const std::uint32_t index, const std::size_t count) noexcept {
    const bool result = static_cast<std::size_t>(index) < count;
    return result;
}

bool optional_in_range(const std::uint32_t index, const std::size_t count) noexcept {
    const bool result = index == no_index || static_cast<std::size_t>(index) < count;
    return result;
}

bool run_in_range(const std::uint32_t first, const std::uint32_t count, const std::size_t total) noexcept {
    const std::size_t end = static_cast<std::size_t>(first) + static_cast<std::size_t>(count);
    const bool result = end <= total;
    return result;
}

std::uint32_t verb_points(const Verb verb) noexcept {
    std::uint32_t points = 0U;
    switch (verb) {
    case Verb::move:
    case Verb::line: points = 1U; break;
    case Verb::quadratic: points = 2U; break;
    case Verb::cubic: points = 3U; break;
    case Verb::close:
    default: break;
    }
    return points;
}

bool valid_verb(const Verb verb) noexcept {
    const std::uint8_t value = static_cast<std::uint8_t>(verb);
    const bool result = value <= 3U || value == 5U;
    return result;
}

// The tables, validated against each other once they are known to lie in
// the block.
struct Tables final {
    std::span<const Verb> verbs{};
    std::span<const Point> points{};
    std::span<const Path> paths{};
    std::span<const Map> maps{};
    std::span<const Paint> paints{};
    std::span<const Stroke> strokes{};
    std::span<const Draw> draws{};
    std::span<const Gradient> gradients{};
    std::span<const Stop> stops{};
    std::span<const std::uint32_t> samples{};
    std::span<const Clip> clips{};
    std::span<const ClipShape> clip_shapes{};
    std::span<const Slot> slots{};
    std::span<const Label> labels{};
    std::size_t name_bytes{0U};
    std::span<const Mask> masks{};
    std::span<const Draw> mask_draws{};
};

template <typename Record>
std::span<const Record> table_at(const std::span<const std::byte> block, const TableRun& run) noexcept {
    const Record* const first = reinterpret_cast<const Record*>(block.data() + run.offset);
    const std::span<const Record> records(first, run.count);
    return records;
}

// Whether every coordinate is finite: x * 0 is zero for a finite x and NaN otherwise, summed
// in four lanes ((x, y) of two points) with no early exit, so the loop is vector multiplies and
// adds, tested once after it.
bool finite_points(const std::span<const Point> points) noexcept {
    const Point* const data = points.data();
    const std::size_t count = points.size();
    std::array<float, 4> lanes{0.0F, 0.0F, 0.0F, 0.0F};
    std::size_t index = 0U;
    for (; index + 2U <= count; index += 2U) {
        const std::array<float, 4> lane{data[index].x, data[index].y, data[index + 1U].x, data[index + 1U].y};
        for (std::size_t k = 0U; k < 4U; ++k) lanes[k] += lane[k] * 0.0F;
    }
    if (index < count) {
        lanes[0] += data[index].x * 0.0F;
        lanes[1] += data[index].y * 0.0F;
    }
    const bool result = lanes[0] == 0.0F && lanes[1] == 0.0F && lanes[2] == 0.0F && lanes[3] == 0.0F;
    return result;
}

bool valid_geometry(const Tables& tables) noexcept {
    for (const Verb verb : tables.verbs) {
        if (!valid_verb(verb)) return false;
    }
    if (!finite_points(tables.points)) return false;
    // The canonical layout's path rule (above): one pass over the verbs.
    std::size_t verb_at = 0U;
    std::size_t point_at = 0U;
    for (const Path& path : tables.paths) {
        if (path.first_verb != verb_at || path.first_point != point_at) return false;
        if (!run_in_range(path.first_verb, path.verb_count, tables.verbs.size())) return false;
        if (!run_in_range(path.first_point, path.point_count, tables.points.size())) return false;
        const std::span<const Verb> run = tables.verbs.subspan(path.first_verb, path.verb_count);
        std::size_t points = 0U;
        for (const Verb verb : run) {
            points += verb_points(verb);
        }
        if (points != path.point_count || !finite_box(path.box)) return false;
        if (!run.empty() && run.front() != Verb::move) return false;
        verb_at += path.verb_count;
        point_at += path.point_count;
    }
    if (verb_at != tables.verbs.size() || point_at != tables.points.size()) return false;
    for (const Map& map : tables.maps) {
        if (!finite_map(map)) return false;
    }
    return true;
}

bool valid_paints(const Tables& tables) noexcept {
    for (const Paint& paint : tables.paints) {
        if (!finite_map(paint.map)) return false;
        switch (paint.kind) {
        case PaintKind::solid: break;
        case PaintKind::slot:
            if (!in_range(paint.slot, tables.slots.size())) return false;
            break;
        case PaintKind::gradient:
            if (!in_range(paint.gradient, tables.gradients.size())) return false;
            break;
        default: return false;
        }
    }
    for (const Stroke& stroke : tables.strokes) {
        if (!finite(stroke.width) || stroke.width < 0.0F) return false;
        if (!finite(stroke.miter_limit) || stroke.miter_limit < 1.0F || !finite(stroke.dash_offset)) return false;
        if (static_cast<std::uint8_t>(stroke.cap) > 2U || static_cast<std::uint8_t>(stroke.join) > 2U) return false;
        if (stroke.non_scaling > 1U || stroke.dash_count > maximum_dashes || (stroke.dash_count % 2U) != 0U) {
            return false;
        }
        for (std::size_t index = 0U; index < stroke.dash_count; ++index) {
            if (!finite(stroke.dashes[index]) || stroke.dashes[index] < 0.0F) return false;
        }
    }
    return true;
}

bool valid_gradients(const Tables& tables) noexcept {
    for (const Gradient& gradient : tables.gradients) {
        if (static_cast<std::uint8_t>(gradient.kind) > 1U || static_cast<std::uint8_t>(gradient.spread) > 2U ||
            static_cast<std::uint8_t>(gradient.interpolation) > 1U) {
            return false;
        }
        const std::array<float, 10> numbers{gradient.x1, gradient.y1, gradient.x2, gradient.y2, gradient.cx,
                                            gradient.cy, gradient.r,  gradient.fx, gradient.fy, gradient.fr};
        for (const float number : numbers) {
            if (!finite(number)) return false;
        }
        if (gradient.stop_count == 0U || gradient.stop_count > maximum_stops) return false;
        if (!run_in_range(gradient.first_stop, gradient.stop_count, tables.stops.size())) return false;
        if (!run_in_range(gradient.first_sample, gradient.sample_count, tables.samples.size())) return false;
        if (gradient.sample_count != 0U && gradient.sample_count != ramp_sample_count(gradient.stop_count)) {
            return false;
        }
        float previous = 0.0F;
        bool slotted = false;
        for (std::uint32_t index = 0U; index < gradient.stop_count; ++index) {
            const Stop& stop = tables.stops[gradient.first_stop + index];
            if (!unit_interval(stop.offset) || stop.offset < previous || !unit_interval(stop.opacity)) return false;
            if (!optional_in_range(stop.slot, tables.slots.size())) return false;
            slotted = slotted || stop.slot != no_index;
            previous = stop.offset;
        }
        if (slotted && gradient.sample_count != 0U) return false;
    }
    return true;
}

// One draws table: its records in range, its group brackets balanced, and
// (`brackets` for the mask draws) its mask brackets balanced and matching
// their records; the main table holds no mask brackets.
//
// It holds the canonical layout's mask rules (above).
bool valid_draw_run(const Tables& tables, const std::span<const Draw> draws, const bool brackets) noexcept {
    std::size_t depth = 0U;
    // The last mask a group of this table named.
    std::uint32_t last_named = no_index;
    // The end_mask index each open mask's record names, innermost last.
    std::array<std::size_t, maximum_mask_nesting> mask_ends{};
    std::size_t masks_open = 0U;
    for (std::size_t at = 0U; at < draws.size(); ++at) {
        const Draw& draw = draws[at];
        if (!unit_interval(draw.opacity) || !finite_box(draw.box)) return false;
        if (static_cast<std::uint8_t>(draw.rule) > 1U) return false;
        if (!optional_in_range(draw.clip, tables.clips.size())) return false;
        if (!optional_in_range(draw.label, tables.labels.size())) return false;
        if (!optional_in_range(draw.mask, tables.masks.size())) return false;
        const bool names_mask = draw.kind == DrawKind::begin_group || draw.kind == DrawKind::begin_mask;
        if (draw.mask != no_index && !names_mask) return false;
        if (draw.kind == DrawKind::begin_group && draw.mask != no_index) {
            if (last_named != no_index && draw.mask <= last_named) return false;
            last_named = draw.mask;
            if (brackets && static_cast<std::size_t>(tables.masks[draw.mask].first_draw) <= at) return false;
        }
        switch (draw.kind) {
        case DrawKind::stroke:
            if (!in_range(draw.stroke, tables.strokes.size())) return false;
            [[fallthrough]];
        case DrawKind::fill:
            if (!in_range(draw.path, tables.paths.size()) || !in_range(draw.paint, tables.paints.size())) return false;
            if (!in_range(draw.map, tables.maps.size())) return false;
            break;
        case DrawKind::begin_group: ++depth; break;
        case DrawKind::end_group:
            if (depth == 0U) return false;
            --depth;
            break;
        case DrawKind::begin_mask: {
            if (!brackets || draw.mask == no_index) return false;
            // The record's run starts after this bracket and ends at its
            // end_mask.
            const Mask& mask = tables.masks[draw.mask];
            const std::size_t end = static_cast<std::size_t>(mask.first_draw) + mask.draw_count;
            if (mask.first_draw != at + 1U || end >= draws.size() || masks_open >= mask_ends.size()) return false;
            // Inside the enclosing mask's run.
            if (masks_open != 0U && end >= mask_ends[masks_open - 1U]) return false;
            mask_ends[masks_open] = end;
            ++masks_open;
            break;
        }
        case DrawKind::end_mask:
            if (!brackets || masks_open == 0U || mask_ends[masks_open - 1U] != at) return false;
            --masks_open;
            break;
        default: return false;
        }
    }
    const bool balanced = depth == 0U && masks_open == 0U;
    return balanced;
}

bool valid_draws(const Tables& tables) noexcept {
    for (const Mask& mask : tables.masks) {
        if (static_cast<std::uint8_t>(mask.mode) > 1U || mask.has_region > 1U || !finite_box(mask.region)) return false;
        if (mask.has_region != 0U && !in_range(mask.region_map, tables.maps.size())) return false;
        if (!run_in_range(mask.first_draw, mask.draw_count, tables.mask_draws.size())) return false;
    }
    const bool valid = valid_draw_run(tables, tables.draws, false) && valid_draw_run(tables, tables.mask_draws, true);
    return valid;
}

bool valid_clips_and_names(const Tables& tables) noexcept {
    for (std::size_t index = 0U; index < tables.clips.size(); ++index) {
        const Clip& clip = tables.clips[index];
        if (!run_in_range(clip.first_shape, clip.shape_count, tables.clip_shapes.size())) return false;
        // A parent comes first, so clips cannot form a cycle.
        if (clip.parent != no_index && static_cast<std::size_t>(clip.parent) >= index) return false;
        if (!finite_box(clip.box)) return false;
    }
    for (const ClipShape& shape : tables.clip_shapes) {
        if (!in_range(shape.path, tables.paths.size()) || !in_range(shape.map, tables.maps.size())) return false;
        if (static_cast<std::uint8_t>(shape.rule) > 1U) return false;
    }
    for (const Slot& slot : tables.slots) {
        if (!run_in_range(slot.name_offset, slot.name_bytes, tables.name_bytes) || slot.current_colour > 1U) {
            return false;
        }
    }
    for (const Label& label : tables.labels) {
        if (!run_in_range(label.id_offset, label.id_bytes, tables.name_bytes)) return false;
        if (!run_in_range(label.class_offset, label.class_bytes, tables.name_bytes)) return false;
    }
    return true;
}

bool valid_frame(const Frame& frame) noexcept {
    const bool flags = frame.has_view_box <= 1U && frame.slice <= 1U && static_cast<std::uint8_t>(frame.align) <= 9U;
    const bool numbers = finite_box(frame.view_box) && finite(frame.width) && finite(frame.height);
    const bool result = flags && numbers && frame.width >= 0.0F && frame.height >= 0.0F;
    return result;
}

std::uint8_t channel(const double value) noexcept {
    double clamped = value;
    if (!(clamped > 0.0)) clamped = 0.0;
    if (clamped > 255.0) clamped = 255.0;
    const std::uint8_t result = static_cast<std::uint8_t>(clamped + 0.5);
    return result;
}

double to_linear(const double encoded) noexcept {
    const double result = encoded <= 0.04045 ? encoded / 12.92 : stxlib::math::pow((encoded + 0.055) / 1.055, 2.4);
    return result;
}

double to_encoded(const double linear) noexcept {
    const double result = linear <= 0.0031308 ? linear * 12.92 : 1.055 * stxlib::math::pow(linear, 1.0 / 2.4) - 0.055;
    return result;
}

} // namespace

std::string_view skipped_name(const Skipped kind) noexcept {
    constexpr std::array<std::string_view, skipped_kinds> names{
        "text",          "image",           "pattern",           "marker",
        "mask",          "filter",          "foreign_object",    "animation",
        "script",        "unknown_element", "invalid_path",      "invalid_value",
        "invalid_reference", "unsupported_selector", "unsupported_clip", "stops_dropped",
        "dashes_dropped", "blend_mode",     "font_relative_length"};
    const std::size_t index = static_cast<std::size_t>(kind);
    const std::string_view name = index < names.size() ? names[index] : std::string_view("unknown");
    return name;
}

std::string_view open_error_name(const OpenError error) noexcept {
    constexpr std::array<std::string_view, 7> names{"none",           "truncated", "bad_magic", "bad_version",
                                                    "bad_byte_order", "bad_table", "bad_record"};
    const std::size_t index = static_cast<std::size_t>(error);
    const std::string_view name = index < names.size() ? names[index] : std::string_view("unknown");
    return name;
}

std::size_t drawing_bytes(const Counts& counts) noexcept {
    std::size_t total = rounded_up(sizeof(DrawingHeader));
    for (std::size_t index = 0U; index < table_count; ++index) {
        const std::size_t bytes = static_cast<std::size_t>(counts.entries[index]) * record_bytes[index];
        total += rounded_up(bytes);
        if (total > maximum_block_bytes) return 0U;
    }
    return total;
}

Drawing Drawing::open(const std::span<const std::byte> block, OpenError& error) noexcept {
    Drawing empty{};
    error = OpenError::truncated;
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(block.data());
    if (block.size() < sizeof(DrawingHeader) || (address % block_alignment) != 0U) return empty;
    DrawingHeader header{};
    std::memcpy(&header, block.data(), sizeof(header));
    if (header.magic != drawing_magic) {
        error = OpenError::bad_magic;
        return empty;
    }
    if (header.byte_order != 0x0102U) {
        error = OpenError::bad_byte_order;
        return empty;
    }
    if (header.version != drawing_version) {
        error = OpenError::bad_version;
        return empty;
    }
    if (header.bytes < sizeof(DrawingHeader) || header.bytes > block.size()) return empty;
    const std::span<const std::byte> own = block.first(header.bytes);
    // Each table lies in the block, after the header and the table before
    // it, aligned for its records.
    error = OpenError::bad_table;
    std::size_t floor = sizeof(DrawingHeader);
    for (std::size_t index = 0U; index < table_count; ++index) {
        const TableRun& run = header.tables[index];
        const std::size_t bytes = static_cast<std::size_t>(run.count) * record_bytes[index];
        if (run.offset < floor || (run.offset % block_alignment) != 0U) return empty;
        if (bytes > own.size() || run.offset > own.size() - bytes) return empty;
        floor = static_cast<std::size_t>(run.offset) + bytes;
    }
    Tables tables{};
    tables.verbs = table_at<Verb>(own, header.tables[0]);
    tables.points = table_at<Point>(own, header.tables[1]);
    tables.paths = table_at<Path>(own, header.tables[2]);
    tables.maps = table_at<Map>(own, header.tables[3]);
    tables.paints = table_at<Paint>(own, header.tables[4]);
    tables.strokes = table_at<Stroke>(own, header.tables[5]);
    tables.draws = table_at<Draw>(own, header.tables[6]);
    tables.gradients = table_at<Gradient>(own, header.tables[7]);
    tables.stops = table_at<Stop>(own, header.tables[8]);
    tables.samples = table_at<std::uint32_t>(own, header.tables[9]);
    tables.clips = table_at<Clip>(own, header.tables[10]);
    tables.clip_shapes = table_at<ClipShape>(own, header.tables[11]);
    tables.slots = table_at<Slot>(own, header.tables[12]);
    tables.labels = table_at<Label>(own, header.tables[13]);
    tables.name_bytes = header.tables[14].count;
    tables.masks = table_at<Mask>(own, header.tables[15]);
    tables.mask_draws = table_at<Draw>(own, header.tables[16]);
    error = OpenError::bad_record;
    if (!valid_geometry(tables) || !valid_paints(tables) || !valid_gradients(tables)) return empty;
    if (!valid_draws(tables) || !valid_clips_and_names(tables) || !valid_frame(header.frame)) return empty;
    Drawing drawing{};
    drawing.bytes_ = own;
    drawing.header_ = reinterpret_cast<const DrawingHeader*>(own.data());
    error = OpenError::none;
    return drawing;
}

template <typename Record>
std::span<const Record> Drawing::table(const Table which) const noexcept {
    if (header_ == nullptr) return std::span<const Record>();
    const TableRun& run = (*header_).tables[static_cast<std::size_t>(which)];
    const std::span<const Record> records = table_at<Record>(bytes_, run);
    return records;
}

std::span<const Verb> Drawing::verbs() const noexcept { return table<Verb>(Table::verbs); }
std::span<const Point> Drawing::points() const noexcept { return table<Point>(Table::points); }
std::span<const Path> Drawing::paths() const noexcept { return table<Path>(Table::paths); }
std::span<const Map> Drawing::maps() const noexcept { return table<Map>(Table::maps); }
std::span<const Paint> Drawing::paints() const noexcept { return table<Paint>(Table::paints); }
std::span<const Stroke> Drawing::strokes() const noexcept { return table<Stroke>(Table::strokes); }
std::span<const Draw> Drawing::draws() const noexcept { return table<Draw>(Table::draws); }
std::span<const Gradient> Drawing::gradients() const noexcept { return table<Gradient>(Table::gradients); }
std::span<const Stop> Drawing::stops() const noexcept { return table<Stop>(Table::stops); }
std::span<const std::uint32_t> Drawing::samples() const noexcept { return table<std::uint32_t>(Table::samples); }
std::span<const Clip> Drawing::clips() const noexcept { return table<Clip>(Table::clips); }
std::span<const ClipShape> Drawing::clip_shapes() const noexcept { return table<ClipShape>(Table::clip_shapes); }
std::span<const Slot> Drawing::slots() const noexcept { return table<Slot>(Table::slots); }
std::span<const Label> Drawing::labels() const noexcept { return table<Label>(Table::labels); }
std::span<const Mask> Drawing::masks() const noexcept { return table<Mask>(Table::masks); }
std::span<const Draw> Drawing::mask_draws() const noexcept { return table<Draw>(Table::mask_draws); }

std::span<const Draw> Drawing::mask_content(const std::uint32_t mask) const noexcept {
    const std::span<const Mask> all = masks();
    if (!in_range(mask, all.size())) return std::span<const Draw>();
    const std::span<const Draw> draws = mask_draws();
    if (!run_in_range(all[mask].first_draw, all[mask].draw_count, draws.size())) return std::span<const Draw>();
    const std::span<const Draw> content = draws.subspan(all[mask].first_draw, all[mask].draw_count);
    return content;
}

std::string_view Drawing::names() const noexcept {
    const std::span<const char> characters = table<char>(Table::names);
    const std::string_view text(characters.data(), characters.size());
    return text;
}

std::string_view Drawing::name(const std::uint32_t offset, const std::uint32_t bytes) const noexcept {
    const std::string_view all = names();
    if (!run_in_range(offset, bytes, all.size())) return std::string_view();
    const std::string_view text = all.substr(offset, bytes);
    return text;
}

std::string_view Drawing::slot_name(const std::uint32_t slot) const noexcept {
    const std::span<const Slot> all = slots();
    if (!in_range(slot, all.size())) return std::string_view();
    const std::string_view text = name(all[slot].name_offset, all[slot].name_bytes);
    return text;
}

std::span<const Verb> Drawing::path_verbs(const std::uint32_t path) const noexcept {
    const std::span<const Path> all = paths();
    if (!in_range(path, all.size())) return std::span<const Verb>();
    const std::span<const Verb> run = verbs().subspan(all[path].first_verb, all[path].verb_count);
    return run;
}

std::span<const Point> Drawing::path_points(const std::uint32_t path) const noexcept {
    const std::span<const Path> all = paths();
    if (!in_range(path, all.size())) return std::span<const Point>();
    const std::span<const Point> run = points().subspan(all[path].first_point, all[path].point_count);
    return run;
}

std::span<const Stop> Drawing::gradient_stops(const std::uint32_t gradient) const noexcept {
    const std::span<const Gradient> all = gradients();
    if (!in_range(gradient, all.size())) return std::span<const Stop>();
    const std::span<const Stop> run = stops().subspan(all[gradient].first_stop, all[gradient].stop_count);
    return run;
}

std::span<const std::uint32_t> Drawing::gradient_samples(const std::uint32_t gradient) const noexcept {
    const std::span<const Gradient> all = gradients();
    if (!in_range(gradient, all.size())) return std::span<const std::uint32_t>();
    const std::span<const std::uint32_t> run = samples().subspan(all[gradient].first_sample, all[gradient].sample_count);
    return run;
}

const Frame& Drawing::frame() const noexcept {
    static const Frame empty{};
    if (header_ == nullptr) return empty;
    return (*header_).frame;
}

const Diagnostics& Drawing::diagnostics() const noexcept {
    static const Diagnostics empty{};
    if (header_ == nullptr) return empty;
    return (*header_).diagnostics;
}

Map multiply(const Map& second, const Map& first) noexcept {
    Map result{};
    result.a = second.a * first.a + second.c * first.b;
    result.b = second.b * first.a + second.d * first.b;
    result.c = second.a * first.c + second.c * first.d;
    result.d = second.b * first.c + second.d * first.d;
    result.e = second.a * first.e + second.c * first.f + second.e;
    result.f = second.b * first.e + second.d * first.f + second.f;
    return result;
}

Point apply(const Map& map, const Point point) noexcept {
    const Point result{map.a * point.x + map.c * point.y + map.e, map.b * point.x + map.d * point.y + map.f};
    return result;
}

Box apply(const Map& map, const Box& box) noexcept {
    if (box.left > box.right || box.top > box.bottom) return box;
    const std::array<Point, 4> corners{apply(map, Point{box.left, box.top}), apply(map, Point{box.right, box.top}),
                                       apply(map, Point{box.left, box.bottom}),
                                       apply(map, Point{box.right, box.bottom})};
    Box result{corners[0].x, corners[0].y, corners[0].x, corners[0].y};
    for (const Point& corner : corners) {
        if (corner.x < result.left) result.left = corner.x;
        if (corner.y < result.top) result.top = corner.y;
        if (corner.x > result.right) result.right = corner.x;
        if (corner.y > result.bottom) result.bottom = corner.y;
    }
    return result;
}

Map frame_map(const Frame& frame, const float width, const float height) noexcept {
    Map map{};
    if (frame.has_view_box == 0U) {
        if (frame.width > 0.0F && frame.height > 0.0F) {
            map.a = width / frame.width;
            map.d = height / frame.height;
        }
        return map;
    }
    const float box_width = frame.view_box.right - frame.view_box.left;
    const float box_height = frame.view_box.bottom - frame.view_box.top;
    if (!(box_width > 0.0F) || !(box_height > 0.0F)) return map;
    float scale_x = width / box_width;
    float scale_y = height / box_height;
    float shift_x = 0.0F;
    float shift_y = 0.0F;
    if (frame.align != Align::none) {
        const float scale = frame.slice != 0U ? (scale_x > scale_y ? scale_x : scale_y)
                                              : (scale_x < scale_y ? scale_x : scale_y);
        scale_x = scale;
        scale_y = scale;
        const std::uint8_t align = static_cast<std::uint8_t>(frame.align) - 1U;
        const float spare_x = width - box_width * scale;
        const float spare_y = height - box_height * scale;
        shift_x = spare_x * 0.5F * static_cast<float>(align % 3U);
        shift_y = spare_y * 0.5F * static_cast<float>(align / 3U);
    }
    map.a = scale_x;
    map.d = scale_y;
    map.e = shift_x - frame.view_box.left * scale_x;
    map.f = shift_y - frame.view_box.top * scale_y;
    return map;
}

std::uint32_t premultiplied_word(const Colour colour) noexcept {
    const std::uint32_t alpha = colour.alpha;
    const std::uint32_t red = (colour.red * alpha + 127U) / 255U;
    const std::uint32_t green = (colour.green * alpha + 127U) / 255U;
    const std::uint32_t blue = (colour.blue * alpha + 127U) / 255U;
    const std::uint32_t word = (alpha << 24U) | (red << 16U) | (green << 8U) | blue;
    return word;
}

bool sample_ramp(const std::span<const Colour> colours, const Interpolation interpolation,
                 const std::span<std::uint32_t> samples) noexcept {
    if (samples.size() != ramp_sample_count(colours.size())) return false;
    if (colours.size() == 1U) {
        samples[0] = premultiplied_word(colours[0]);
        return true;
    }
    const bool linear = interpolation == Interpolation::linear_rgb;
    std::size_t sample = 0U;
    for (std::size_t span = 0U; span + 1U < colours.size(); ++span) {
        const Colour from = colours[span];
        const Colour to = colours[span + 1U];
        const std::array<double, 3> from_rgb{from.red / 255.0, from.green / 255.0, from.blue / 255.0};
        const std::array<double, 3> to_rgb{to.red / 255.0, to.green / 255.0, to.blue / 255.0};
        for (std::uint32_t step = 0U; step <= ramp_steps; ++step) {
            const double weight = static_cast<double>(step) / static_cast<double>(ramp_steps);
            std::array<double, 3> mixed{};
            for (std::size_t index = 0U; index < 3U; ++index) {
                const double start = linear ? to_linear(from_rgb[index]) : from_rgb[index];
                const double end = linear ? to_linear(to_rgb[index]) : to_rgb[index];
                const double value = start + (end - start) * weight;
                mixed[index] = linear ? to_encoded(value) : value;
            }
            const double alpha = static_cast<double>(from.alpha) +
                                 (static_cast<double>(to.alpha) - static_cast<double>(from.alpha)) * weight;
            const Colour colour{channel(mixed[0] * 255.0), channel(mixed[1] * 255.0), channel(mixed[2] * 255.0),
                                channel(alpha)};
            samples[sample] = premultiplied_word(colour);
            ++sample;
        }
    }
    return true;
}

} // namespace stx_svg
