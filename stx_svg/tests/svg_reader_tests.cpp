// Tests of the SVG reader (include/stx_svg/reader.hpp), the drawing
// (drawing.hpp) and the pack (pack.hpp): shapes and their paths, the
// cascade (attributes, <style> rules, the style attribute), use instancing,
// slots for currentColor and var(), gradients and their ramps, clips,
// groups for opacity, diagnostics, every named refusal a small file can
// reach, validation of a damaged block, and a pack's round trip.

#include "stx_svg/pack.hpp"
#include "stx_svg/reader.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void check(const bool condition, const char* const text, const int line) {
    if (condition) return;
    ++failures;
    std::fprintf(stderr, "svg_reader_tests:%d: CHECK(%s) failed\n", line, text);
}

#define CHECK(condition) check((condition), #condition, __LINE__)

stx_svg::OwnedDrawing read(const std::string_view text, const stx_svg::Limits& limits = stx_svg::Limits{}) {
    stx_svg::OwnedDrawing owned = stx_svg::read_drawing(std::span<const char>(text.data(), text.size()), limits);
    return owned;
}

std::size_t count_kind(const stx_svg::Drawing& drawing, const stx_svg::DrawKind kind) {
    std::size_t count = 0U;
    for (const stx_svg::Draw& draw : drawing.draws()) {
        if (draw.kind == kind) ++count;
    }
    return count;
}

// A move takes the view with the block: the source is left empty, never a
// drawing into a block it no longer owns (state-machine audit H4; the class
// is owners whose view outlives a move).
void test_move_leaves_source_empty() {
    stx_svg::OwnedDrawing first = read("<svg xmlns='http://www.w3.org/2000/svg'><rect width='4' height='4'/></svg>");
    CHECK(first.succeeded() && first.drawing().valid());
    stx_svg::OwnedDrawing second(std::move(first));
    CHECK(second.drawing().valid() && second.drawing().draws().size() == 1U);
    CHECK(!first.drawing().valid());
    stx_svg::OwnedDrawing third;
    third = std::move(second);
    CHECK(third.drawing().valid() && !second.drawing().valid());
}

void test_shapes() {
    const stx_svg::OwnedDrawing owned = read(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' width='48' height='48'>"
        "<rect x='2' y='3' width='10' height='5' fill='#ff0000'/>"
        "<circle cx='12' cy='12' r='4' fill='none' stroke='blue' stroke-width='2'/>"
        "<path d='M0 0 L 10 0 L 10 10 Z' fill='rgb(0, 128, 0)'/>"
        "<line x1='0' y1='0' x2='5' y2='5' stroke='black'/>"
        "<polygon points='0,0 4,0 4,4'/>"
        "</svg>");
    CHECK(owned.succeeded());
    const stx_svg::Drawing& drawing = owned.drawing();
    CHECK(drawing.valid());
    CHECK(drawing.draws().size() == 5U);
    CHECK(count_kind(drawing, stx_svg::DrawKind::stroke) == 2U);
    CHECK(drawing.frame().has_view_box == 1U && drawing.frame().width == 48.0F);
    if (drawing.draws().size() == 5U) {
        const stx_svg::Draw& rect = drawing.draws()[0];
        CHECK(rect.kind == stx_svg::DrawKind::fill);
        const stx_svg::Paint& paint = drawing.paints()[rect.paint];
        CHECK(paint.kind == stx_svg::PaintKind::solid && paint.colour.red == 255U && paint.colour.green == 0U);
        CHECK(drawing.path_verbs(rect.path).size() == 5U);
        CHECK(drawing.path_points(rect.path).size() == 4U);
        CHECK(drawing.paths()[rect.path].box.left == 2.0F && drawing.paths()[rect.path].box.bottom == 8.0F);
        const stx_svg::Draw& circle = drawing.draws()[1];
        CHECK(circle.kind == stx_svg::DrawKind::stroke);
        CHECK(drawing.strokes()[circle.stroke].width == 2.0F);
        CHECK(drawing.path_verbs(circle.path).size() == 6U);
    }
    CHECK(drawing.diagnostics().clean());
}

void test_cascade() {
    const stx_svg::OwnedDrawing owned = read(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
        "<style>.a{fill:#00ff00} #b{fill:#0000ff} rect{fill:#111111} g > rect{fill:red}</style>"
        "<g fill='#ffffff'><rect class='a' width='1' height='1'/>"
        "<rect id='b' class='a' width='1' height='1'/>"
        "<rect class='a' style='fill:#123456' width='1' height='1'/>"
        "<rect width='1' height='1' fill='#777777'/></g>"
        "</svg>");
    CHECK(owned.succeeded());
    const stx_svg::Drawing& drawing = owned.drawing();
    CHECK(drawing.draws().size() == 4U);
    if (drawing.draws().size() == 4U) {
        CHECK(drawing.paints()[drawing.draws()[0].paint].colour.green == 255U);
        CHECK(drawing.paints()[drawing.draws()[1].paint].colour.blue == 255U);
        CHECK(drawing.paints()[drawing.draws()[2].paint].colour.red == 0x12U);
        // A type rule outweighs a presentation attribute.
        CHECK(drawing.paints()[drawing.draws()[3].paint].colour.red == 0x11U);
        const stx_svg::Label& label = drawing.labels()[drawing.draws()[1].label];
        CHECK(drawing.name(label.id_offset, label.id_bytes) == "b");
    }
    // The child combinator is not followed.
    CHECK(drawing.diagnostics().count(stx_svg::Skipped::unsupported_selector) == 1U);
}

void test_use_and_slots() {
    const stx_svg::OwnedDrawing owned = read(
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' viewBox='0 0 10 10'>"
        "<defs><path id='p' d='M0 0 H 4 V 4 Z' fill='currentColor'/></defs>"
        "<use href='#p'/><use xlink:href='#p' x='5' style='color:#ff0000'/>"
        "<rect width='1' height='1' fill='var(--accent, #3366cc)'/>"
        "</svg>");
    CHECK(owned.succeeded());
    const stx_svg::Drawing& drawing = owned.drawing();
    CHECK(drawing.draws().size() == 3U);
    CHECK(drawing.slots().size() == 2U);
    if (drawing.draws().size() == 3U && drawing.slots().size() == 2U) {
        // One path for both uses, two maps.
        CHECK(drawing.draws()[0].path == drawing.draws()[1].path);
        CHECK(drawing.maps()[drawing.draws()[1].map].e == 5.0F);
        CHECK(drawing.slot_name(0U) == "currentColor" && drawing.slots()[0].current_colour == 1U);
        CHECK(drawing.slot_name(1U) == "accent" && drawing.slots()[1].fallback.blue == 0xCCU);
        CHECK(drawing.paints()[drawing.draws()[2].paint].kind == stx_svg::PaintKind::slot);
    }
}

void test_gradient() {
    const stx_svg::OwnedDrawing owned = read(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
        "<linearGradient id='base'><stop offset='0' stop-color='#ff0000'/><stop offset='100%' stop-color='#0000ff'"
        " stop-opacity='0.5'/></linearGradient>"
        "<linearGradient id='g' href='#base' x2='0' y2='1'/>"
        "<rect x='2' y='2' width='4' height='8' fill='url(#g)'/>"
        "</svg>");
    CHECK(owned.succeeded());
    const stx_svg::Drawing& drawing = owned.drawing();
    CHECK(drawing.gradients().size() == 1U && drawing.stops().size() == 2U);
    if (drawing.gradients().size() == 1U && drawing.draws().size() == 1U) {
        const stx_svg::Gradient& gradient = drawing.gradients()[0];
        CHECK(gradient.x2 == 0.0F && gradient.y2 == 1.0F);
        const std::span<const std::uint32_t> samples = drawing.gradient_samples(0U);
        CHECK(samples.size() == stx_svg::ramp_steps + 1U);
        if (!samples.empty()) {
            CHECK(samples.front() == 0xFFFF0000U);
            CHECK(samples.back() == stx_svg::premultiplied_word(stx_svg::Colour{0U, 0U, 255U, 128U}));
        }
        const stx_svg::Paint& paint = drawing.paints()[drawing.draws()[0].paint];
        // Bounding-box units: the box's size and origin in the map.
        CHECK(paint.kind == stx_svg::PaintKind::gradient && paint.map.a == 4.0F && paint.map.d == 8.0F &&
              paint.map.e == 2.0F);
    }
}

void test_clip_and_groups() {
    const stx_svg::OwnedDrawing owned = read(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
        "<clipPath id='c'><circle cx='5' cy='5' r='3'/><rect width='2' height='2'/></clipPath>"
        "<g clip-path='url(#c)' opacity='0.5'><rect width='10' height='10'/></g>"
        "<rect width='3' height='3' fill='red' stroke='blue' opacity='0.25'/>"
        "<text>dropped</text><image href='a.png'/>"
        "</svg>");
    CHECK(owned.succeeded());
    const stx_svg::Drawing& drawing = owned.drawing();
    CHECK(count_kind(drawing, stx_svg::DrawKind::begin_group) == 2U);
    CHECK(count_kind(drawing, stx_svg::DrawKind::end_group) == 2U);
    CHECK(drawing.clips().size() == 1U && drawing.clip_shapes().size() == 2U);
    if (!drawing.draws().empty()) {
        const stx_svg::Draw& group = drawing.draws()[0];
        CHECK(group.kind == stx_svg::DrawKind::begin_group && group.clip == 0U && group.opacity == 0.5F);
    }
    CHECK(drawing.diagnostics().count(stx_svg::Skipped::text) == 1U);
    CHECK(drawing.diagnostics().count(stx_svg::Skipped::image) == 1U);
}

void test_refusals() {
    CHECK(read("<html/>").failure().error == stx_svg::ReadError::not_svg);
    CHECK(read("<svg").failure().error == stx_svg::ReadError::xml);
    const stx_svg::OwnedDrawing cycle =
        read("<svg xmlns='http://www.w3.org/2000/svg'><g id='a'><use href='#a'/></g></svg>");
    CHECK(cycle.failure().error == stx_svg::ReadError::reference_cycle);
    stx_svg::Limits tight{};
    tight.draws = 2U;
    const stx_svg::OwnedDrawing many = read(
        "<svg xmlns='http://www.w3.org/2000/svg'><rect width='1' height='1'/><rect width='1' height='1'/>"
        "<rect width='1' height='1'/></svg>",
        tight);
    CHECK(many.failure().error == stx_svg::ReadError::draws_exceeded);
    // A use blow-up of empty groups stops at the visit limit.
    stx_svg::Limits visits{};
    visits.visits = 64U;
    const stx_svg::OwnedDrawing blowup = read(
        "<svg xmlns='http://www.w3.org/2000/svg'><defs><g id='a'/>"
        "<g id='b'><use href='#a'/><use href='#a'/><use href='#a'/><use href='#a'/></g>"
        "<g id='c'><use href='#b'/><use href='#b'/><use href='#b'/><use href='#b'/></g></defs>"
        "<use href='#c'/><use href='#c'/><use href='#c'/><use href='#c'/></svg>",
        visits);
    CHECK(blowup.failure().error == stx_svg::ReadError::visits_exceeded);
    stx_svg::Limits small{};
    small.input_bytes = 8U;
    CHECK(read("<svg xmlns='http://www.w3.org/2000/svg'/>", small).failure().error ==
          stx_svg::ReadError::input_too_large);
}

void test_path_errors() {
    // Drawn up to the first error.
    const stx_svg::OwnedDrawing owned =
        read("<svg xmlns='http://www.w3.org/2000/svg'><path d='M0 0 L 5 5 L 5 x'/></svg>");
    CHECK(owned.succeeded());
    CHECK(owned.drawing().draws().size() == 1U);
    CHECK(owned.drawing().verbs().size() == 2U);
    CHECK(owned.drawing().diagnostics().count(stx_svg::Skipped::invalid_path) == 1U);
}

void test_validation_and_pack() {
    const stx_svg::OwnedDrawing first = read("<svg xmlns='http://www.w3.org/2000/svg'><rect width='1' height='1'/></svg>");
    const stx_svg::OwnedDrawing second = read("<svg xmlns='http://www.w3.org/2000/svg'><circle r='1'/></svg>");
    CHECK(first.succeeded() && second.succeeded());
    const std::vector<stx_svg::PackInput> inputs{{"b/second", second.drawing().bytes()}, {"a", first.drawing().bytes()}};
    std::vector<std::byte> bytes;
    CHECK(stx_svg::write_pack(inputs, bytes));
    stx_svg::OpenError error = stx_svg::OpenError::none;
    const stx_svg::Pack pack = stx_svg::Pack::open(bytes, error);
    CHECK(error == stx_svg::OpenError::none && pack.count() == 2U);
    CHECK(pack.find("b/second") == 1U && pack.find("missing") == pack.count());
    CHECK(pack.drawing(pack.find("a")).draws().size() == 1U);
    std::vector<std::byte> overlap = bytes;
    stx_svg::PackHeader pack_header{};
    std::memcpy(&pack_header, overlap.data(), sizeof(pack_header));
    pack_header.names_offset = 0U;
    std::memcpy(overlap.data(), &pack_header, sizeof(pack_header));
    const stx_svg::Pack header_names = stx_svg::Pack::open(overlap, error);
    CHECK(error == stx_svg::OpenError::bad_table && !header_names.valid());
    pack_header.names_offset = 0xFFFFFFFFU;
    std::memcpy(overlap.data(), &pack_header, sizeof(pack_header));
    const stx_svg::Pack outside_names = stx_svg::Pack::open(overlap, error);
    CHECK(error == stx_svg::OpenError::bad_table && !outside_names.valid());
    overlap = bytes;
    stx_svg::PackEntry first_entry{};
    stx_svg::PackEntry second_entry{};
    std::memcpy(&first_entry, overlap.data() + pack_header.entries_offset, sizeof(first_entry));
    std::memcpy(&second_entry, overlap.data() + pack_header.entries_offset + sizeof(first_entry), sizeof(second_entry));
    second_entry.drawing_offset = first_entry.drawing_offset;
    second_entry.drawing_bytes = first_entry.drawing_bytes;
    std::memcpy(overlap.data() + pack_header.entries_offset + sizeof(first_entry), &second_entry, sizeof(second_entry));
    const stx_svg::Pack shared_run = stx_svg::Pack::open(overlap, error);
    CHECK(error == stx_svg::OpenError::bad_record && !shared_run.valid());
    const std::vector<stx_svg::PackInput> twice{{"a", first.drawing().bytes()}, {"a", second.drawing().bytes()}};
    CHECK(!stx_svg::write_pack(twice, bytes));
    // A damaged verb is refused by open.
    const std::span<const std::byte> block = first.drawing().bytes();
    std::vector<std::byte> damaged(block.begin(), block.end());
    stx_svg::DrawingHeader header{};
    std::memcpy(&header, damaged.data(), sizeof(header));
    damaged[header.tables[static_cast<std::size_t>(stx_svg::Table::verbs)].offset] = std::byte{9};
    stx_svg::OwnedDrawing reopened = stx_svg::OwnedDrawing::adopt(damaged, error);
    CHECK(error == stx_svg::OpenError::bad_record && !reopened.drawing().valid());
}

void test_frame_map() {
    stx_svg::Frame frame{};
    frame.has_view_box = 1U;
    frame.view_box = stx_svg::Box{0.0F, 0.0F, 10.0F, 20.0F};
    const stx_svg::Map map = stx_svg::frame_map(frame, 40.0F, 40.0F);
    // Meet: scale 2, centred horizontally.
    CHECK(map.a == 2.0F && map.d == 2.0F && map.e == 10.0F && map.f == 0.0F);
}

} // namespace

// Masks as a class: a masked shape and a masked group are groups naming
// their mask; each mask's content is its own run of the mask draws table,
// bracketed, with the region and mode the file gives; a mask used inside
// its own content, and bounding-box content units on a group, are drawn
// unmasked and counted; a masked shape inside a mask's content nests its
// own mask's run inside the outer one.
void test_masks() {
    const stx_svg::OwnedDrawing owned = read(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
        "<mask id='m'><rect width='10' height='5' fill='white'/></mask>"
        "<mask id='a' mask-type='alpha' maskUnits='userSpaceOnUse' x='1' y='1' width='8' height='8'>"
        "<circle cx='5' cy='5' r='4' fill='black' mask='url(#m)'/></mask>"
        "<mask id='loop'><rect width='4' height='4' mask='url(#loop)'/></mask>"
        "<mask id='box' maskContentUnits='objectBoundingBox'><rect width='1' height='1' fill='white'/></mask>"
        "<rect width='10' height='10' fill='red' mask='url(#m)'/>"
        "<g mask='url(#a)'><rect width='10' height='10' fill='blue'/></g>"
        "<rect width='2' height='2' mask='url(#loop)'/>"
        "<g mask='url(#box)'><rect width='3' height='3'/></g>"
        "</svg>");
    CHECK(owned.succeeded());
    const stx_svg::Drawing& drawing = owned.drawing();
    std::size_t masked_groups = 0U;
    for (const stx_svg::Draw& draw : drawing.draws()) {
        CHECK(draw.kind != stx_svg::DrawKind::begin_mask && draw.kind != stx_svg::DrawKind::end_mask);
        if (draw.kind == stx_svg::DrawKind::begin_group && draw.mask != stx_svg::no_index) ++masked_groups;
    }
    // The red rect, the blue group and the looping rect's own mask; the
    // box-unit group is drawn unmasked.
    CHECK(masked_groups == 3U);
    CHECK(drawing.diagnostics().count(stx_svg::Skipped::mask) == 2U);
    CHECK(drawing.masks().size() >= 4U);
    std::size_t alpha_masks = 0U;
    for (std::uint32_t index = 0U; index < drawing.masks().size(); ++index) {
        const stx_svg::Mask& mask = drawing.masks()[index];
        const std::span<const stx_svg::Draw> content = drawing.mask_content(index);
        CHECK(content.size() == mask.draw_count);
        CHECK(mask.first_draw >= 1U && drawing.mask_draws()[mask.first_draw - 1U].kind == stx_svg::DrawKind::begin_mask);
        CHECK(drawing.mask_draws()[mask.first_draw + mask.draw_count].kind == stx_svg::DrawKind::end_mask);
        CHECK(mask.has_region == 1U);
        if (mask.mode == stx_svg::MaskMode::alpha) {
            ++alpha_masks;
            CHECK(mask.region.left == 1.0F && mask.region.right == 9.0F);
            // The circle is masked itself: a group naming m, and m's run
            // nested inside this one.
            bool nested = false;
            for (const stx_svg::Draw& draw : content) nested = nested || draw.kind == stx_svg::DrawKind::begin_mask;
            CHECK(nested);
        }
    }
    CHECK(alpha_masks == 1U);
}

// A drawing's tables with one draw record replaced, reopened.
stx_svg::OpenError reopened_with(const stx_svg::Drawing& drawing, const stx_svg::Table table, const std::size_t at,
                                 const stx_svg::Draw& draw) {
    const std::span<const std::byte> block = drawing.bytes();
    std::vector<std::byte> changed(block.begin(), block.end());
    stx_svg::DrawingHeader header{};
    std::memcpy(&header, changed.data(), sizeof(header));
    const std::size_t offset = header.tables[static_cast<std::size_t>(table)].offset + at * sizeof(stx_svg::Draw);
    std::memcpy(changed.data() + offset, &draw, sizeof(draw));
    stx_svg::OpenError error = stx_svg::OpenError::none;
    const stx_svg::OwnedDrawing reopened = stx_svg::OwnedDrawing::adopt(changed, error);
    CHECK(error != stx_svg::OpenError::none || reopened.drawing().valid());
    return error;
}

// Mask uses as a class: whatever a pack holds, a mask is named only by a
// group or its bracket, by at most one group of each table, and from the
// mask draws only ahead of where its content begins, so a mask is never
// played inside its own content, directly or through another mask, and
// never once per use of a shared record (the 2026-12-20 audit's k^32,
// R-021). Each way of breaking that layout is refused at open; the
// reader's own layout opens.
void test_mask_uses_refused() {
    const stx_svg::OwnedDrawing owned = read(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
        "<mask id='m'><rect width='10' height='5' fill='white'/></mask>"
        "<mask id='a'><circle cx='5' cy='5' r='4' fill='white' mask='url(#m)'/></mask>"
        "<rect width='10' height='10' fill='red' mask='url(#a)'/>"
        "<g mask='url(#m)'><rect width='10' height='10' fill='blue'/></g>"
        "</svg>");
    CHECK(owned.succeeded());
    const stx_svg::Drawing& drawing = owned.drawing();
    // The two main groups, and the group inside a's content naming m's
    // second record.
    std::vector<std::size_t> main_groups{};
    for (std::size_t at = 0U; at < drawing.draws().size(); ++at) {
        const stx_svg::Draw& draw = drawing.draws()[at];
        if (draw.kind == stx_svg::DrawKind::begin_group && draw.mask != stx_svg::no_index) main_groups.push_back(at);
    }
    CHECK(main_groups.size() == 2U);
    std::size_t inner_group = drawing.mask_draws().size();
    std::size_t first_fill = drawing.draws().size();
    for (std::size_t at = 0U; at < drawing.mask_draws().size(); ++at) {
        const stx_svg::Draw& draw = drawing.mask_draws()[at];
        if (draw.kind == stx_svg::DrawKind::begin_group && draw.mask != stx_svg::no_index) inner_group = at;
    }
    for (std::size_t at = 0U; at < drawing.draws().size(); ++at) {
        if (drawing.draws()[at].kind == stx_svg::DrawKind::fill) {
            first_fill = at;
            break;
        }
    }
    CHECK(inner_group < drawing.mask_draws().size() && first_fill < drawing.draws().size());
    if (main_groups.size() != 2U || inner_group >= drawing.mask_draws().size() ||
        first_fill >= drawing.draws().size()) {
        return;
    }
    // The reader's layout, written back unchanged, opens.
    CHECK(reopened_with(drawing, stx_svg::Table::draws, main_groups[0], drawing.draws()[main_groups[0]]) ==
          stx_svg::OpenError::none);
    // Two groups of one table sharing a mask.
    stx_svg::Draw shared = drawing.draws()[main_groups[1]];
    shared.mask = drawing.draws()[main_groups[0]].mask;
    CHECK(reopened_with(drawing, stx_svg::Table::draws, main_groups[1], shared) != stx_svg::OpenError::none);
    // A group inside a mask's content naming every mask whose content
    // begins at or before it: its own enclosing mask among them.
    for (std::uint32_t mask = 0U; mask < drawing.masks().size(); ++mask) {
        if (drawing.masks()[mask].first_draw > inner_group) continue;
        stx_svg::Draw looping = drawing.mask_draws()[inner_group];
        looping.mask = mask;
        CHECK(reopened_with(drawing, stx_svg::Table::mask_draws, inner_group, looping) != stx_svg::OpenError::none);
    }
    // A shape naming a mask: only groups and brackets name one.
    stx_svg::Draw masked_fill = drawing.draws()[first_fill];
    masked_fill.mask = 0U;
    CHECK(reopened_with(drawing, stx_svg::Table::draws, first_fill, masked_fill) != stx_svg::OpenError::none);
}

// The work block parse() asks for `text`, or 0 when it is refused.
struct Block16 final {
    alignas(stx_svg::reader_block_alignment) std::byte bytes[stx_svg::reader_block_alignment];
};

std::size_t work_bytes_of(const std::string& text) {
    const std::span<const char> svg(text.data(), text.size());
    const stx_svg::Limits limits{};
    const std::size_t xml_bytes = stx_svg::Reader::xml_block_bytes(svg, limits);
    if (xml_bytes == 0U) return 0U;
    const std::size_t chunks = (xml_bytes + stx_svg::reader_block_alignment - 1U) / stx_svg::reader_block_alignment;
    const std::unique_ptr<Block16[]> block(new Block16[chunks]);
    stx_svg::Reader reader{};
    const std::span<std::byte> xml_block(reinterpret_cast<std::byte*>(block.get()), xml_bytes);
    if (reader.parse(svg, limits, xml_block).error != stx_svg::ReadError::none) return 0U;
    const std::size_t result = reader.work_bytes();
    return result;
}

// `count` rectangles, after `head` and before `tail`.
std::string rectangles(const std::size_t count, const std::string_view head, const std::string_view tail) {
    std::string text = "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>";
    text += head;
    for (std::size_t index = 0U; index < count; ++index) text += "<rect width='1' height='1'/>";
    text += tail;
    text += "</svg>";
    return text;
}

// The class: what the work block holds for revisits (a use or a mask)
// grows with the nodes a walk can visit twice, never with the whole
// document. A use of one small element beside many plain rectangles costs
// at most a few bytes a node more than the same document without the use.
// The negative control puts the rectangles inside the element the use
// names: then every one of them is revisited, and the block must grow by
// a style memo for each, so the measure sees a memo per node when there is
// one.
void test_work_block_follows_revisits() {
    constexpr std::size_t few = 10U;
    constexpr std::size_t many = 4000U;
    const std::string_view used_head = "<defs><circle id='c' r='1'/></defs><use href='#c'/>";
    const std::size_t plain_few = work_bytes_of(rectangles(few, "", ""));
    const std::size_t plain_many = work_bytes_of(rectangles(many, "", ""));
    const std::size_t used_few = work_bytes_of(rectangles(few, used_head, ""));
    const std::size_t used_many = work_bytes_of(rectangles(many, used_head, ""));
    const std::size_t grouped_few = work_bytes_of(rectangles(few, "<g id='g'>", "</g><use href='#g'/>"));
    const std::size_t grouped_many = work_bytes_of(rectangles(many, "<g id='g'>", "</g><use href='#g'/>"));
    CHECK(plain_few != 0U && plain_many != 0U && used_few != 0U && used_many != 0U && grouped_few != 0U &&
          grouped_many != 0U);
    const long long plain_growth = static_cast<long long>(plain_many) - static_cast<long long>(plain_few);
    const long long used_growth = static_cast<long long>(used_many) - static_cast<long long>(used_few);
    const long long grouped_growth = static_cast<long long>(grouped_many) - static_cast<long long>(grouped_few);
    const long long added = static_cast<long long>(many - few);
    CHECK(used_growth - plain_growth <= added * 16);
    // The negative control: a memo for every revisited node.
    CHECK(grouped_growth - plain_growth >= added * 256);
}

// Deterministic outlines separate SVG positioning from the host font.
struct MeasureLetters final : stx_svg::TextSource {
    bool outline(std::string_view text, const stx_svg::TextStyle& style,
                 stx_svg::TextOutline& result) noexcept override {
        static constexpr stx_svg::Verb verbs[]{stx_svg::Verb::move, stx_svg::Verb::line,
                                               stx_svg::Verb::line, stx_svg::Verb::close};
        static constexpr stx_svg::Point points[]{{0, 0}, {1, 0}, {0, -1}};
        CHECK(style.size == 20 && style.weight == 700 && style.italic);
        CHECK(text == "A" || text == "&" || text == "C");
        result = {verbs, points, 10};
        return true;
    }
};

void test_text_and_selection() {
    constexpr std::string_view xml =
        "<svg width='120' height='60'><style>.heavy{font-weight:bold}</style>"
        "<rect width='120' height='60'/><g id='g' class='heavy' font-style='italic' transform='translate(4 0)'>"
        "<text font-size='20' x='60' y='25' text-anchor='middle'>A<tspan id='amp' dx='2' dy='.5em'>"
        "&amp;</tspan>C</text></g></svg>";
    const std::span<const char> bytes(xml.data(), xml.size());
    MeasureLetters letters;
    const stx_svg::OwnedDrawing group = stx_svg::read_drawing(bytes, {}, {&letters, "g"});
    CHECK(group.succeeded());
    if (!group.succeeded()) { return; }
    const stx_svg::Drawing& d = group.drawing();
    CHECK(d.diagnostics().clean() && d.draws().size() == 3);
    if (d.draws().size() != 3) { return; }
    CHECK(d.maps()[d.draws()[0].map].e == 48);
    CHECK(d.maps()[d.draws()[1].map].e == 60);
    CHECK(d.maps()[d.draws()[2].map].e == 70);
    CHECK(d.maps()[d.draws()[2].map].f == 35);
    const stx_svg::OwnedDrawing item = stx_svg::read_drawing(bytes, {}, {&letters, "amp"});
    CHECK(item.succeeded() && item.drawing().draws().size() == 1);
    if (item.succeeded() && !item.drawing().draws().empty()) {
        CHECK(item.drawing().maps()[item.drawing().draws()[0].map].e == 60);
    }
    CHECK(stx_svg::read_drawing(bytes, {}, {&letters, "absent"}).failure().error ==
          stx_svg::ReadError::missing_element);
    stx_svg::Limits limits{};
    limits.points = 2;
    CHECK(stx_svg::read_drawing(bytes, limits, {&letters, "amp"}).failure().error ==
          stx_svg::ReadError::points_exceeded);
}

// Outlines of any text: one triangle a run, advancing 0.5 em a byte.
struct AnyLetters final : stx_svg::TextSource {
    bool outline(std::string_view text, const stx_svg::TextStyle& style,
                 stx_svg::TextOutline& result) noexcept override {
        static constexpr stx_svg::Verb verbs[]{stx_svg::Verb::move, stx_svg::Verb::line,
                                               stx_svg::Verb::line, stx_svg::Verb::close};
        static constexpr stx_svg::Point points[]{{0, 0}, {4, 0}, {0, -4}};
        result = {verbs, points, 0.5F * style.size * static_cast<float>(text.size())};
        return true;
    }
};

// The document of the selection tests, with a slot in each top-level group
// for content an edit adds there.
std::string selection_document(const std::string_view left, const std::string_view middle,
                               const std::string_view right) {
    std::string text =
        "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' "
        "viewBox='0 0 120 40' width='120' height='40'>"
        "<style>.warm{fill:#c03000}</style>"
        "<defs><linearGradient id='ramp'><stop offset='0' stop-color='#f00'/><stop offset='1' stop-color='#00f'/>"
        "</linearGradient><clipPath id='cut'><rect width='30' height='30'/></clipPath>"
        "<g id='mark'><circle cx='5' cy='5' r='4' fill='currentColor'/></g></defs>"
        "<g id='left' transform='translate(2 2)' opacity='0.5'>"
        "<rect id='box' width='20' height='20' fill='url(#ramp)'/>";
    text += left;
    text += "</g><g id='middle' clip-path='url(#cut)' transform='translate(40 0)'>"
            "<use id='stamp' xlink:href='#mark' x='3'/>"
            "<path id='tick' class='warm' d='M0 0 L10 10' stroke='var(--accent, #08f)'/>";
    text += middle;
    text += "</g><g id='right' transform='translate(80 4)' font-size='10'>"
            "<text id='label' y='12'>Hi<tspan id='tail' dx='2'>there</tspan></text>";
    text += right;
    text += "</g></svg>";
    return text;
}

std::vector<std::byte> item_bytes(const std::string& svg, const std::string_view element) {
    AnyLetters letters;
    const stx_svg::OwnedDrawing owned =
        stx_svg::read_drawing(std::span<const char>(svg.data(), svg.size()), {}, {&letters, element});
    CHECK(owned.succeeded());
    if (!owned.succeeded()) return {};
    const std::span<const std::byte> bytes = owned.drawing().bytes();
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

// The class: an item's drawing depends on the item, the elements holding
// it and what they reference, never on the rest of the document. Every item
// is read from the document and from one where the other groups gained
// shapes, text, an image, a gradient use, opacity and a clip; the drawings
// must be byte for byte the same. An edit inside the item's own group must
// show. An element path selects what the id selects.
void test_selection_is_independent_of_the_rest() {
    struct Item final {
        std::string_view id;
        std::string_view path;
        int group;
    };
    static constexpr Item items[]{
        {"left", "/svg/g[1]", 0},  {"box", "/svg/g[1]/rect", 0}, {"middle", "/svg/g[2]", 1},
        {"stamp", "/svg/g[2]/use", 1}, {"tick", "/svg/g[2]/path", 1}, {"right", "/svg/g[3]", 2},
        {"label", "/svg/g[3]/text", 2}, {"tail", "/svg/g[3]/text/tspan", 2},
    };
    constexpr std::string_view extra =
        "<g opacity='0.25' clip-path='url(#cut)'><rect x='1' width='3' height='3' fill='url(#ramp)'/>"
        "<text y='5'>more</text><image width='2' height='2' href='a.png'/>"
        "<circle r='2' fill='var(--other, #123)' stroke='black'/></g>";
    const std::string plain = selection_document({}, {}, {});
    for (const Item& item : items) {
        const std::string_view left = item.group == 0 ? std::string_view() : extra;
        const std::string_view middle = item.group == 1 ? std::string_view() : extra;
        const std::string_view right = item.group == 2 ? std::string_view() : extra;
        const std::string edited = selection_document(left, middle, right);
        const std::vector<std::byte> alone = item_bytes(plain, item.id);
        CHECK(!alone.empty());
        CHECK(alone == item_bytes(edited, item.id));
        CHECK(alone == item_bytes(plain, item.path));
    }
    // Edits beside a group show in the group's own drawing.
    const std::string inside = selection_document(extra, {}, {});
    CHECK(item_bytes(plain, "left") != item_bytes(inside, "left"));
    // The tail keeps its place after "Hi" (0.5 em a byte, plus dx).
    AnyLetters letters;
    const stx_svg::OwnedDrawing tail =
        stx_svg::read_drawing(std::span<const char>(plain.data(), plain.size()), {}, {&letters, "tail"});
    CHECK(tail.succeeded() && tail.drawing().draws().size() == 1U);
    if (tail.succeeded() && tail.drawing().draws().size() == 1U) {
        CHECK(tail.drawing().maps()[tail.drawing().draws()[0].map].e == 80.0F + 10.0F + 2.0F);
    }
    for (const std::string_view wrong : {"/svg/g[4]", "/g", "/svg/g[0]", "/svg/g[", "/svg//g", "/svg/g[x]"}) {
        CHECK(stx_svg::read_drawing(std::span<const char>(plain.data(), plain.size()), {}, {&letters, wrong})
                  .failure()
                  .error == stx_svg::ReadError::missing_element);
    }
}

// Square letters for the text layout tests: each character 0.5 em wide
// and tall, after its dx and dy, spacing after each, glyphs scaled; the
// face's ascent 0.75 em and descent 0.25 em; one line under a decorated
// run. Every style it is asked with is kept (its borrowed text copied).
// Its bidi: an upper-case letter is right to left, a lower-case one left
// to right; inside an RLO or RLE (to the next PDF) every character is
// right to left; a space between two letters of one level takes it.
struct GridLetters final : stx_svg::TextSource {
    std::vector<stx_svg::Verb> verbs{};
    std::vector<stx_svg::Point> points{};
    std::vector<stx_svg::Box> lines{};
    std::vector<std::string> texts{};
    std::vector<stx_svg::TextStyle> styles{};
    std::vector<std::string> families{};
    std::vector<std::string> languages{};
    std::vector<std::string> paths{};
    std::size_t font_runs{};
    void font_run(std::string_view text) noexcept override {
        static_cast<void>(text);
        ++font_runs;
    }
    bool levels(std::string_view text, const bool rtl, std::span<std::uint8_t> levels) noexcept override {
        const std::uint8_t base = rtl ? 1U : 0U;
        bool overridden = false;
        for (std::size_t at = 0U; at < text.size(); ++at) {
            const std::string_view rest = text.substr(at);
            if (rest.starts_with("\xE2\x80\xAE") || rest.starts_with("\xE2\x80\xAB")) overridden = true;
            if (rest.starts_with("\xE2\x80\xAC")) overridden = false;
            const char letter = text[at];
            std::uint8_t level = base;
            if (overridden) {
                level = 1U;
            } else if (letter >= 'A' && letter <= 'Z') {
                level = 1U;
            } else if (letter >= 'a' && letter <= 'z') {
                level = rtl ? std::uint8_t{2U} : std::uint8_t{0U};
            }
            levels[at] = level;
        }
        // A space between two letters of one level takes it (rule N1).
        for (std::size_t at = 0U; at < text.size(); ++at) {
            if (text[at] != ' ' || overridden) continue;
            std::size_t before = at;
            while (before > 0U && text[before - 1U] == ' ') --before;
            std::size_t after = at;
            while (after < text.size() && text[after] == ' ') ++after;
            if (before > 0U && after < text.size() && levels[before - 1U] == levels[after]) {
                levels[at] = levels[after];
            }
        }
        return true;
    }
    bool outline(std::string_view text, const stx_svg::TextStyle& style,
                 stx_svg::TextOutline& result) noexcept override {
        texts.emplace_back(text);
        families.emplace_back(style.family);
        languages.emplace_back(style.language);
        paths.emplace_back(style.path);
        stx_svg::TextStyle kept = style;
        kept.positions = {};
        kept.family = {};
        kept.language = {};
        kept.path = {};
        styles.push_back(kept);
        verbs.clear();
        points.clear();
        lines.clear();
        const float width = 0.5F * style.size;
        float x = 0.0F;
        float y = 0.0F;
        std::size_t index = 0U;
        for (std::size_t at = 0U; at < text.size(); ++at) {
            if ((static_cast<unsigned char>(text[at]) & 0xC0U) == 0x80U) continue;
            if (index < style.positions.size()) {
                x += style.positions[index].x;
                y += style.positions[index].y;
            }
            if (text[at] != ' ') {
                verbs.insert(verbs.end(), {stx_svg::Verb::move, stx_svg::Verb::line, stx_svg::Verb::line,
                                           stx_svg::Verb::line, stx_svg::Verb::close});
                const float right = x + width * style.scale;
                points.insert(points.end(), {{x, y - width}, {right, y - width}, {right, y}, {x, y}});
            }
            x += width * style.scale + style.spacing;
            if (text[at] == ' ') x += style.word_spacing;
            ++index;
        }
        result = stx_svg::TextOutline{};
        result.verbs = verbs;
        result.points = points;
        result.advance = x;
        result.rise = y;
        result.ascent = 0.75F * style.size;
        result.descent = 0.25F * style.size;
        if (style.decoration != 0U) {
            lines.push_back(stx_svg::Box{0.0F, 1.0F, x, 2.0F});
            result.lines = lines;
        }
        return true;
    }
};

struct Placed final {
    float x;
    float y;
};

// Where each draw of `xml`'s drawing stands (its map's translation).
std::vector<Placed> placed_draws(const std::string_view xml, GridLetters& letters) {
    const stx_svg::OwnedDrawing owned =
        stx_svg::read_drawing(std::span<const char>(xml.data(), xml.size()), {}, {&letters, {}});
    CHECK(owned.succeeded());
    std::vector<Placed> placed{};
    if (!owned.succeeded()) return placed;
    const stx_svg::Drawing& drawing = owned.drawing();
    for (const stx_svg::Draw& draw : drawing.draws()) {
        if (draw.kind != stx_svg::DrawKind::fill) continue;
        placed.push_back(Placed{drawing.maps()[draw.map].e, drawing.maps()[draw.map].f});
    }
    return placed;
}

bool near(const float value, const float wanted) {
    const bool close = std::fabs(value - wanted) < 0.01F;
    return close;
}

bool places_are(const std::string_view xml, const std::vector<Placed>& wanted) {
    GridLetters letters;
    const std::vector<Placed> placed = placed_draws(xml, letters);
    bool same = placed.size() == wanted.size();
    for (std::size_t index = 0U; same && index < placed.size(); ++index) {
        same = near(placed[index].x, wanted[index].x) && near(placed[index].y, wanted[index].y);
    }
    if (!same) {
        std::fprintf(stderr, "svg_reader_tests: %.*s placed", static_cast<int>(xml.size()), xml.data());
        for (const Placed& at : placed) std::fprintf(stderr, " (%g, %g)", at.x, at.y);
        std::fprintf(stderr, "\n");
    }
    return same;
}

// The class: the reader's side of text (positions across elements,
// chunks and anchors, textLength over runs, textPath runs, textArea lines,
// white space, the text properties' cascade) placed by the rules, with a
// provider whose glyphs are squares. Sizes are 16 unless set: a letter is
// 8 wide, a line 16 high with its baseline 12 down.
void test_text_layout() {
    // Lists reach into tspans, and a nearer list wins.
    CHECK(places_are("<svg><text x='10 20 30' y='5'>a<tspan>bc</tspan></text></svg>",
                     {{10, 5}, {20, 5}, {30, 5}}));
    CHECK(places_are("<svg><text x='0 100 200'><tspan x='50'>ab</tspan>c</text></svg>",
                     {{50, 0}, {100, 0}, {200, 0}}));
    // A space between elements belongs before the next one's characters.
    CHECK(places_are("<svg><text><tspan x='10'>a</tspan> <tspan x='50'>b</tspan></text></svg>",
                     {{10, 0}, {50, 0}}));
    // Each absolute position begins a chunk, anchored on its own.
    CHECK(places_are("<svg><text x='10 50' text-anchor='end'>ab</text></svg>", {{2, 0}, {42, 0}}));
    CHECK(places_are("<svg><text x='50' text-anchor='middle'>ab<tspan dx='4'>cd</tspan></text></svg>",
                     {{32, 0}, {52, 0}}));
    // textLength over two runs: spacing shared after all but the last
    // character, or glyphs stretched.
    CHECK(places_are("<svg><text textLength='100'>ab<tspan>cd</tspan></text></svg>", {{0, 0}, {61.333F, 0}}));
    CHECK(places_are("<svg><text textLength='64' lengthAdjust='spacingAndGlyphs'>ab<tspan>cd</tspan></text></svg>",
                     {{0, 0}, {32, 0}}));
    // dy moves the rest of the text element down.
    CHECK(places_are("<svg><text y='10'>a<tspan dy='5'>b</tspan>c</text></svg>", {{0, 10}, {8, 15}, {16, 15}}));
    // textArea: words fill lines, spaces at a break go, tbreak forces one.
    CHECK(places_are("<svg><textArea width='40'>aaaa bb cc</textArea></svg>", {{0, 12}, {0, 28}, {24, 28}}));
    CHECK(places_are("<svg><textArea width='100' text-align='center'>ab<tbreak/>c</textArea></svg>",
                     {{42, 12}, {46, 28}}));
    CHECK(places_are("<svg><textArea x='5' y='5' width='16' height='20'>aa bb</textArea></svg>", {{5, 17}}));
    CHECK(places_are("<svg><textArea width='100' height='100' display-align='after'>a</textArea></svg>",
                     {{0, 96}}));
    CHECK(places_are("<svg><textArea width='24'>a<tspan font-size='32'>b</tspan> c</textArea></svg>",
                     {{0, 24}, {8, 24}, {0, 44}}));
    // A decorated run draws its line as a second path.
    CHECK(places_are("<svg><text text-decoration='underline'>ab</text></svg>", {{0, 0}, {0, 0}}));

    // White space (SVG 1.1 10.15) and the text properties as the provider
    // sees them.
    GridLetters letters;
    (void)placed_draws("<svg><text>  a \n  b  </text><text>a\nb</text>"
                       "<text xml:space='preserve'> a\tb </text></svg>",
                       letters);
    CHECK(std::find(letters.texts.begin(), letters.texts.end(), "a b") != letters.texts.end());
    CHECK(std::find(letters.texts.begin(), letters.texts.end(), "ab") != letters.texts.end());
    CHECK(std::find(letters.texts.begin(), letters.texts.end(), " a b ") != letters.texts.end());
    GridLetters styled;
    (void)placed_draws("<svg><text style='font: italic bold 12px serif' baseline-shift='super' "
                       "dominant-baseline='hanging' letter-spacing='2' text-decoration='overline'>a"
                       "<tspan alignment-baseline='middle' baseline-shift='-3' font-weight='lighter' "
                       "text-decoration='line-through' font-size='larger'>b</tspan></text></svg>",
                       styled);
    CHECK(!styled.styles.empty());
    if (styled.styles.size() >= 2U) {
        const stx_svg::TextStyle& a = styled.styles[styled.styles.size() - 2U];
        const stx_svg::TextStyle& b = styled.styles.back();
        CHECK(a.italic && a.weight == 700 && a.size == 12.0F && styled.families[styled.families.size() - 2U] == "serif");
        // baseline-shift's em is the size when it is read: the attribute
        // comes before the style attribute's font (SVG 1.1 6.4).
        CHECK(near(a.baseline_shift, 16.0F / 3.0F) && a.alignment == stx_svg::TextBaseline::hanging);
        CHECK(a.spacing == 2.0F && a.decoration == stx_svg::text_overline);
        CHECK(near(b.baseline_shift, 16.0F / 3.0F - 3.0F) && b.alignment == stx_svg::TextBaseline::middle);
        CHECK(b.weight == 400 && near(b.size, 14.4F));
        CHECK(b.decoration == (stx_svg::text_overline | stx_svg::text_line_through));
    }
    // A textPath's runs continue along the path from where the last one
    // ended, the chunk anchored as a whole.
    GridLetters along;
    (void)placed_draws("<svg><defs><path id='p' d='M0 0 H200'/></defs><text text-anchor='middle'>"
                       "<textPath href='#p' startOffset='5'>ab<tspan>cd</tspan></textPath></text></svg>",
                       along);
    CHECK(along.styles.size() >= 2U);
    if (along.styles.size() >= 2U) {
        const stx_svg::TextStyle& first = along.styles[along.styles.size() - 2U];
        const stx_svg::TextStyle& second = along.styles.back();
        CHECK(along.paths[along.paths.size() - 2U] == "M0 0 H200" && first.start_offset == 5.0F &&
              !first.offset_fraction);
        CHECK(near(first.path_advance, -16.0F) && near(second.path_advance, 0.0F));
    }
}

// Each fill draw's path box, in its own coordinates.
std::vector<stx_svg::Box> draw_boxes(const std::string_view xml, GridLetters& letters) {
    const stx_svg::OwnedDrawing owned =
        stx_svg::read_drawing(std::span<const char>(xml.data(), xml.size()), {}, {&letters, {}});
    CHECK(owned.succeeded());
    std::vector<stx_svg::Box> boxes{};
    if (!owned.succeeded()) return boxes;
    const stx_svg::Drawing& drawing = owned.drawing();
    for (const stx_svg::Draw& draw : drawing.draws()) {
        if (draw.kind == stx_svg::DrawKind::fill) boxes.push_back(drawing.paths()[draw.path].box);
    }
    return boxes;
}

// The class: an SVG font's glyphs follow the same geometry as a
// provider's: along a textPath at their distance on it, facing its
// direction; turned about the em box's centre by the glyph orientations,
// in horizontal and vertical text. Em 0.01 at size 10: "a" is 6 wide, its
// box 5 by 5 from its origin; the em box 10 high, its centre 3 above the
// baseline.
void test_text_svg_font_geometry() {
    static constexpr std::string_view font =
        "<defs><path id='h' d='M10 20 L110 20'/><path id='v' d='M50 10 L50 110'/>"
        "<font horiz-adv-x='600'><font-face font-family='T' units-per-em='1000'/>"
        "<glyph unicode='a' d='M0 0h500v500h-500z'/></font></defs>";
    const std::string open = std::string("<svg>") + std::string(font);
    GridLetters along;
    const std::vector<stx_svg::Box> straight =
        draw_boxes(open + "<text font-family='T' font-size='10'><textPath href='#h'>aa</textPath></text></svg>", along);
    CHECK(along.texts.empty() && straight.size() == 2U);
    if (straight.size() == 2U) {
        CHECK(near(straight[0].left, 10.0F) && near(straight[0].right, 15.0F) && near(straight[0].top, 15.0F) &&
              near(straight[0].bottom, 20.0F));
        CHECK(near(straight[1].left, 16.0F) && near(straight[1].right, 21.0F));
    }
    // Down the path the glyphs turn a quarter clockwise: their tops face
    // right of the path.
    GridLetters falling;
    const std::vector<stx_svg::Box> turned =
        draw_boxes(open + "<text font-family='T' font-size='10'><textPath href='#v'>a</textPath></text></svg>",
                   falling);
    CHECK(turned.size() == 1U);
    if (turned.size() == 1U) {
        CHECK(near(turned[0].left, 50.0F) && near(turned[0].right, 55.0F) && near(turned[0].top, 10.0F) &&
              near(turned[0].bottom, 15.0F));
    }
    // glyph-orientation-horizontal 180: the glyph turned about (3, -3).
    GridLetters over;
    const std::vector<stx_svg::Box> upside =
        draw_boxes(open + "<text font-family='T' font-size='10' glyph-orientation-horizontal='180'>a</text></svg>",
                   over);
    CHECK(upside.size() == 1U);
    if (upside.size() == 1U) {
        CHECK(near(upside[0].left, 1.0F) && near(upside[0].right, 6.0F) && near(upside[0].top, -6.0F) &&
              near(upside[0].bottom, -1.0F));
    }
    // Vertical, auto: a Latin glyph turns 90 degrees, its em box centred
    // on the column; with 0 it stands upright from its vertical origin.
    GridLetters column;
    const std::vector<stx_svg::Box> sideways =
        draw_boxes(open + "<text font-family='T' font-size='10' writing-mode='tb'>a"
                          "<tspan glyph-orientation-vertical='0'>a</tspan></text></svg>",
                   column);
    CHECK(sideways.size() == 2U);
    if (sideways.size() == 2U) {
        CHECK(near(sideways[0].left, -3.0F) && near(sideways[0].right, 2.0F) && near(sideways[0].top, 0.0F) &&
              near(sideways[0].bottom, 5.0F));
        CHECK(near(sideways[1].right - sideways[1].left, 5.0F));
    }
}

// The class: arabic-form follows the Unicode joining types over the
// Arabic blocks. Dual-joining letters (U+0628, and U+0750 from Arabic
// Supplement) take initial, medial and terminal forms between joining
// neighbours; a right-joining letter (alef) joins only the letter before
// it; transparent marks (fatha) are skipped; presentation forms (U+FE91)
// do not join. Joining crosses element boundaries inside a chunk (a
// letter styled mid-word, a mark in its own tspan) and stops at a new
// chunk. Each glyph is 0.1 wide and its advance says its form.
void test_text_arabic_forms() {
    static constexpr std::string_view font =
        "<svg><defs><font><font-face font-family='A' units-per-em='1000'/>"
        "<missing-glyph horiz-adv-x='0'/>"
        "<glyph unicode='\xD8\xA8' arabic-form='isolated' horiz-adv-x='100' d='M0 0h10v10z'/>"
        "<glyph unicode='\xD8\xA8' arabic-form='initial' horiz-adv-x='200' d='M0 0h10v10z'/>"
        "<glyph unicode='\xD8\xA8' arabic-form='medial' horiz-adv-x='300' d='M0 0h10v10z'/>"
        "<glyph unicode='\xD8\xA8' arabic-form='terminal' horiz-adv-x='400' d='M0 0h10v10z'/>"
        "<glyph unicode='\xD8\xA7' arabic-form='isolated' horiz-adv-x='500' d='M0 0h10v10z'/>"
        "<glyph unicode='\xD8\xA7' arabic-form='terminal' horiz-adv-x='600' d='M0 0h10v10z'/>"
        "<glyph unicode='\xDD\x90' arabic-form='initial' horiz-adv-x='700' d='M0 0h10v10z'/>"
        "<glyph unicode='\xDD\x90' arabic-form='terminal' horiz-adv-x='800' d='M0 0h10v10z'/>"
        "<glyph unicode='\xEF\xBA\x91' horiz-adv-x='900' d='M0 0h10v10z'/>"
        "<glyph unicode='\xD9\x8E' horiz-adv-x='0' d='M0 0h10v10z'/>"
        "</font></defs><text font-family='A' font-size='10'>";
    struct FormCase final {
        std::string_view text;
        std::vector<float> lefts;
    };
    const std::vector<FormCase> cases{
        {"\xD8\xA8\xD8\xA8\xD8\xA8", {0.0F, 2.0F, 5.0F}},
        {"\xD8\xA7\xD8\xA8", {0.0F, 5.0F}},
        {"\xD8\xA8\xD8\xA7", {0.0F, 2.0F}},
        {"\xD8\xA8\xD9\x8E\xD8\xA8", {0.0F, 2.0F, 2.0F}},
        {"\xDD\x90\xDD\x90", {0.0F, 7.0F}},
        {"\xEF\xBA\x91\xD8\xA8", {0.0F, 9.0F}},
        {"\xD8\xA8<tspan fill='red'>\xD8\xA8</tspan>\xD8\xA8", {0.0F, 2.0F, 5.0F}},
        {"\xD8\xA8<tspan>\xD9\x8E</tspan>\xD8\xA8", {0.0F, 2.0F, 2.0F}},
        {"<tspan>\xD8\xA8</tspan>\xD8\xA7", {0.0F, 2.0F}},
        {"\xD8\xA8<tspan x='50'>\xD8\xA8</tspan>", {0.0F, 50.0F}},
    };
    for (const FormCase& entry : cases) {
        GridLetters letters;
        const std::string xml = std::string(font) + std::string(entry.text) + "</text></svg>";
        const stx_svg::OwnedDrawing owned =
            stx_svg::read_drawing(std::span<const char>(xml.data(), xml.size()), {}, {&letters, {}});
        CHECK(owned.succeeded());
        if (!owned.succeeded()) continue;
        // Each glyph's left edge in the text's user space.
        std::vector<float> lefts{};
        const stx_svg::Drawing& drawing = owned.drawing();
        for (const stx_svg::Draw& draw : drawing.draws()) {
            if (draw.kind != stx_svg::DrawKind::fill) continue;
            lefts.push_back(drawing.paths()[draw.path].box.left + drawing.maps()[draw.map].e);
        }
        bool same = lefts.size() == entry.lefts.size();
        for (std::size_t index = 0U; same && index < lefts.size(); ++index) {
            same = near(lefts[index], entry.lefts[index]);
        }
        if (!same) {
            std::fprintf(stderr, "svg_reader_tests: arabic forms of %s:", xml.c_str());
            for (const float left : lefts) std::fprintf(stderr, " %g", static_cast<double>(left));
            std::fprintf(stderr, "\n");
        }
        CHECK(same);
    }
}

// The class: the rest of text, each rule placed by its own numbers with
// the square letters. Bidi: a chunk's runs and pieces of one level in
// visual order (UAX #9 L2) across elements, right-to-left chunks from
// their right edge, unicode-bidi overrides, textArea lines in visual order
// and aligned from their right edge; the pen after a textPath; vertical
// text; the language, kerning and orientation a run is shaped with; and
// SVG fonts (glyph choice, ligature order, advances, kerning,
// missing-glyph), which the provider never sees.
void test_text_rest() {
    // Upper case is right to left: "CD" and "EF" swap places.
    CHECK(places_are("<svg><text direction='ltr'>ab<tspan>CD</tspan>EF</text></svg>",
                     {{0, 0}, {32, 0}, {16, 0}}));
    // A right-to-left chunk: its start at its right edge (x 100).
    CHECK(places_are("<svg><text x='100' direction='rtl'>ab<tspan>CD</tspan></text></svg>", {{84, 0}, {68, 0}}));
    CHECK(places_are("<svg><text x='100' direction='rtl' text-anchor='end'>ab<tspan>CD</tspan></text></svg>",
                     {{116, 0}, {100, 0}}));
    // bidi-override: the overridden runs reverse though lower case.
    CHECK(places_are("<svg><text>ab<tspan unicode-bidi='bidi-override' direction='rtl'>c<tspan>d</tspan>"
                     "</tspan></text></svg>",
                     {{0, 0}, {24, 0}, {16, 0}}));
    // A textArea line: its words in visual order, a right-to-left area
    // aligned from its right edge at text-align start.
    CHECK(places_are("<svg><textArea width='100' direction='rtl'>ab</textArea></svg>", {{84, 12}}));
    CHECK(places_are("<svg><textArea width='100' direction='rtl' text-align='end'>ab</textArea></svg>",
                     {{0, 12}}));
    CHECK(places_are("<svg><textArea width='100' direction='ltr'>ab CD EF</textArea></svg>",
                     {{0, 12}, {48, 12}, {24, 12}}));
    // The pen after a textPath is at its path's end.
    CHECK(places_are("<svg><defs><path id='p' d='M10 20 L50 20'/></defs><text><textPath href='#p'>a</textPath>"
                     "b</text></svg>",
                     {{0, 0}, {50, 20}}));
    CHECK(places_are("<svg><defs><path id='q' d='M10 20 L50 20 L50 60 Z' transform='translate(5 0)'/></defs>"
                     "<text><textPath href='#q'>a</textPath>b</text></svg>",
                     {{0, 0}, {15, 20}}));
    // Vertical text runs down, anchored along y.
    CHECK(places_are("<svg><text x='10' y='20' writing-mode='tb'>ab<tspan>cd</tspan></text></svg>",
                     {{10, 20}, {10, 36}}));
    CHECK(places_are("<svg><text x='10' y='20' writing-mode='tb' text-anchor='middle'>ab<tspan dy='4' dx='2'>cd"
                     "</tspan></text></svg>",
                     {{10, 2}, {12, 22}}));
    GridLetters shaped;
    (void)placed_draws("<svg><text direction='ltr' xml:lang='ko' kerning='2' writing-mode='tb' "
                       "glyph-orientation-vertical='90'>ab<tspan lang='ja' glyph-orientation-vertical='auto'>CD"
                       "</tspan></text><text glyph-orientation-horizontal='180'>x</text></svg>",
                       shaped);
    CHECK(shaped.styles.size() >= 3U);
    if (shaped.styles.size() >= 3U) {
        const std::size_t last = shaped.styles.size() - 1U;
        CHECK(shaped.languages[last - 2U] == "ko" && shaped.languages[last - 1U] == "ja");
        CHECK(!shaped.styles[last - 2U].kerning && near(shaped.styles[last - 2U].spacing, 2.0F));
        CHECK(shaped.styles[last - 2U].vertical && shaped.styles[last - 2U].vertical_orientation == 90);
        CHECK(shaped.styles[last - 1U].vertical_orientation == -1);
        CHECK(shaped.styles[last - 1U].ordered && shaped.styles[last - 1U].rtl);
        CHECK(!shaped.styles[last].vertical && shaped.styles[last].horizontal_orientation == 180);
    }
    // An SVG font: em 0.01 at size 10. "a" is 6 wide, kerned 1 closer to
    // another "a"; "fi" is one glyph (listed before "f"), 5 wide by the
    // font's horiz-adv-x; "z" takes the missing-glyph, 3 wide.
    GridLetters fonted;
    const std::vector<stx_svg::Box> boxes = draw_boxes(
        "<svg><defs><font horiz-adv-x='500'><font-face font-family='Test Font' units-per-em='1000'/>"
        "<missing-glyph horiz-adv-x='300' d='M0 0h300v300h-300z'/>"
        "<glyph unicode='a' horiz-adv-x='600' d='M0 0h500v500h-500z'/>"
        "<glyph unicode='fi' d='M0 0h400v400z'/><glyph unicode='f' d='M0 0h100v100z'/>"
        "<hkern u1='a' u2='U+0061' k='100'/></font></defs>"
        "<text font-family=\"'Test Font', serif\" font-size='10'>aafiz</text></svg>",
        fonted);
    CHECK(fonted.texts.empty() && fonted.font_runs != 0U);
    CHECK(boxes.size() == 4U);
    if (boxes.size() == 4U) {
        CHECK(near(boxes[0].left, 0.0F) && near(boxes[0].right, 5.0F) && near(boxes[0].top, -5.0F));
        CHECK(near(boxes[1].left, 5.0F) && near(boxes[1].right, 10.0F));
        CHECK(near(boxes[2].left, 11.0F) && near(boxes[2].right, 15.0F) && near(boxes[2].top, -4.0F));
        CHECK(near(boxes[3].left, 16.0F) && near(boxes[3].right, 19.0F) && near(boxes[3].top, -3.0F));
    }
    // A generic family first keeps the provider.
    GridLetters generic;
    (void)draw_boxes("<svg><defs><font><font-face font-family='Test'/><glyph unicode='a' d='M0 0h1v1z'/></font>"
                     "</defs><text font-family='serif, Test'>a</text></svg>",
                     generic);
    CHECK(!generic.texts.empty());
    test_text_svg_font_geometry();
    test_text_arabic_forms();
    // Vertical text in a textArea: its lines are columns from the right
    // edge (a column as wide as the line's ascent and descent, the em
    // centred), each line running down from the top.
    CHECK(places_are("<svg><textArea writing-mode='tb' width='100' height='30'>ab cd</textArea></svg>",
                     {{92, 0}, {76, 0}}));
    // Vertical text on a path: the provider is asked for vertical runs
    // that follow the path.
    GridLetters down;
    (void)placed_draws("<svg><defs><path id='p' d='M10 10 L10 100'/></defs><text writing-mode='tb'>"
                       "<textPath href='#p'>ab</textPath></text></svg>",
                       down);
    CHECK(!down.styles.empty() && down.styles.back().vertical && !down.paths.back().empty());
}

// The class: the reader asks for every run in each of its walks, places
// it from the measuring walks' results, and the writing walk agrees with
// the counting walk (a disagreement is ReadError::internal). Every text
// feature, alone and together, under a use: each reads, twice to the same
// bytes.
void test_text_walks_agree() {
    static constexpr std::string_view documents[]{
        "<svg><text x='1 2 3' dy='1 2' rotate='5 10'>abcdef<tspan x='40' dx='1 1'>gh</tspan> ij</text></svg>",
        "<svg><text text-anchor='middle' x='60'>a<tspan x='30 40' text-anchor='end'>bc</tspan>d</text></svg>",
        "<svg><text textLength='90'>ab <tspan textLength='20' lengthAdjust='spacingAndGlyphs'>cd</tspan></text>"
        "</svg>",
        "<svg><defs><path id='p' d='M0 10 C40 0 80 20 120 10'/></defs><text font-size='9'>"
        "<textPath href='#p' startOffset='50%' text-anchor='middle'>ab<tspan dy='2'>cd</tspan> e"
        "</textPath>f</text></svg>",
        "<svg><textArea x='2' y='2' width='30' height='40' text-align='end' display-align='center' "
        "line-increment='10'>one two<tbreak/>three <tspan font-size='20'>four</tspan> five six</textArea>"
        "</svg>",
        "<svg><textArea width='auto'>no wrap at all</textArea><text>x</text></svg>",
        "<svg><text text-decoration='underline overline' baseline-shift='sub' dominant-baseline='central'>"
        "a<a><tspan alignment-baseline='hanging'>b</tspan></a></text></svg>",
        "<svg><defs><text id='t' x='5 15' textLength='50'>ab<tspan>cd</tspan></text>"
        "<textArea id='w' width='20'>aa bb cc</textArea></defs><use href='#t'/><use href='#t' y='20'/>"
        "<use href='#w' x='40'/><use href='#w' x='80'/></svg>",
        "<svg><text xml:space='preserve'>  a  <tspan xml:space='default'>  b  </tspan>  </text></svg>",
        "<svg><text font-size='0'>hidden</text><text x='1 2'>a<tspan font-size='0'>b</tspan>c</text></svg>",
        "<svg><text x='50' direction='rtl' text-anchor='middle'>ab<tspan unicode-bidi='embed' direction='ltr'>CD"
        "<tspan unicode-bidi='isolate-override'>ef</tspan></tspan>GH<tspan x='10 20' dy='3'>ij</tspan></text>"
        "</svg>",
        "<svg><textArea width='30' direction='rtl' text-align='center'>ab CD ef<tbreak/>GH "
        "<tspan unicode-bidi='plaintext'>ij KL</tspan></textArea></svg>",
        "<svg><defs><path id='p' d='M0 0 C10 10 20 0 30 10'/></defs><text direction='rtl'>"
        "<textPath href='#p'>AB<tspan>cd</tspan></textPath>ef<textPath href='#p'>G</textPath></text></svg>",
        "<svg><text x='5 6' y='5' writing-mode='tb' glyph-orientation-vertical='0' textLength='40' "
        "text-decoration='underline'>ab<tspan rotate='30' dx='1'>cd</tspan></text></svg>",
        "<svg><defs><font id='f' horiz-adv-x='400' vert-adv-y='900'><font-face font-family='F' "
        "units-per-em='1000' ascent='700' descent='-300' underline-position='-50'/>"
        "<missing-glyph d='M0 0h10v10z'/><glyph unicode='a' arabic-form='isolated' d='M0 0h20v20z'/>"
        "<glyph unicode='\xD8\xA8' arabic-form='initial' d='M0 0h30v30z'/><glyph unicode='b' lang='en' "
        "orientation='h' d='M0 0h40v40z'/><hkern g1='x' g2='y' k='5'/><vkern u1='a' u2='a' k='3'/></font>"
        "</defs><text font-family='F' xml:lang='en-GB' text-decoration='underline overline'>ab\xD8\xA8\xD8\xA8"
        "</text><text font-family='F' writing-mode='tb' direction='rtl'>aab</text><use href='#t'/>"
        "<text id='t' font-family='F' textLength='30' lengthAdjust='spacingAndGlyphs'>ba</text></svg>",
    };
    for (const std::string_view document : documents) {
        GridLetters first;
        GridLetters second;
        const std::span<const char> bytes(document.data(), document.size());
        const stx_svg::OwnedDrawing one = stx_svg::read_drawing(bytes, {}, {&first, {}});
        const stx_svg::OwnedDrawing two = stx_svg::read_drawing(bytes, {}, {&second, {}});
        CHECK(one.succeeded() && two.succeeded());
        if (!one.succeeded() || !two.succeeded()) {
            std::fprintf(stderr, "svg_reader_tests: %s on %.*s\n",
                         std::string(stx_svg::read_error_name(one.failure().error)).c_str(),
                         static_cast<int>(document.size()), document.data());
            continue;
        }
        CHECK(!one.drawing().draws().empty());
        const std::span<const std::byte> left = one.drawing().bytes();
        const std::span<const std::byte> right = two.drawing().bytes();
        CHECK(left.size() == right.size() && std::memcmp(left.data(), right.data(), left.size()) == 0);
        CHECK(first.texts == second.texts);
    }
}

// The class, for text: a text item's drawing (a tspan, a textPath, a
// textArea, a whole text) depends on the text element holding it, never
// on the text elsewhere, whose chunks, textLength records and textArea
// segments are counted in the same tables.
void test_text_selection_is_independent() {
    static constexpr std::string_view groups[3][2] = {
        {"<g id='one' transform='translate(0 10)'><text id='t1' x='10 20' textLength='80'>ab"
         "<tspan id='s1' dx='3' rotate='15'>cd</tspan></text>",
         "</g>"},
        {"<g id='two' transform='translate(0 40)'><text text-anchor='middle'><textPath id='tp' href='#p'>ef"
         "<tspan id='s2' dy='2'>gh</tspan></textPath></text>",
         "</g>"},
        {"<g id='three' transform='translate(0 70)'><textArea id='ta' width='30' text-align='center'>ij kl"
         "<tspan id='s3' font-size='20'> mn</tspan><tbreak/>op</textArea>",
         "</g>"},
    };
    constexpr std::string_view extra =
        "<text x='1 2 3' textLength='9' text-anchor='end'>xyz<tspan x='4'>w</tspan></text>"
        "<textArea width='5'>p q<tbreak/>r</textArea>"
        "<text><textPath href='#p'>s<tspan>t</tspan></textPath></text>"
        "<text direction='rtl' unicode-bidi='bidi-override'>AB<tspan>cd</tspan></text>"
        "<textArea width='9' direction='rtl'>E f</textArea><text writing-mode='tb'>g</text>";
    struct Item final {
        std::string_view id;
        int group;
    };
    static constexpr Item items[]{{"one", 0}, {"t1", 0}, {"s1", 0}, {"two", 1}, {"tp", 1},
                                  {"s2", 1},  {"three", 2}, {"ta", 2}, {"s3", 2}};
    for (const Item& item : items) {
        std::string plain = "<svg><defs><path id='p' d='M0 0 H300'/></defs>";
        std::string edited = plain;
        for (int group = 0; group < 3; ++group) {
            plain += groups[group][0];
            plain += groups[group][1];
            edited += groups[group][0];
            if (group != item.group) edited += extra;
            edited += groups[group][1];
        }
        plain += "</svg>";
        edited += "</svg>";
        GridLetters alone_letters;
        GridLetters edited_letters;
        const stx_svg::OwnedDrawing alone = stx_svg::read_drawing(std::span<const char>(plain.data(), plain.size()),
                                                                  {}, {&alone_letters, item.id});
        const stx_svg::OwnedDrawing beside = stx_svg::read_drawing(
            std::span<const char>(edited.data(), edited.size()), {}, {&edited_letters, item.id});
        CHECK(alone.succeeded() && beside.succeeded());
        if (!alone.succeeded() || !beside.succeeded()) continue;
        CHECK(!alone.drawing().draws().empty());
        const std::span<const std::byte> left = alone.drawing().bytes();
        const std::span<const std::byte> right = beside.drawing().bytes();
        const bool same = left.size() == right.size() && std::memcmp(left.data(), right.data(), left.size()) == 0;
        CHECK(same);
        if (!same) std::fprintf(stderr, "svg_reader_tests: %.*s depends on the rest\n",
                                static_cast<int>(item.id.size()), item.id.data());
    }
}

// The class: the reader's output depends on its input alone, and every
// input either refuses by a name other than internal or gives a drawing
// that Drawing::open accepts (the counting and writing walks agree, the
// layout is canonical, every index in range). The robustness battery in
// GUI.Forms (its stock icon generator under ASan) found a reader defect
// that a read of any file shows to a sanitizer (d38d040); this sweep reads
// a corpus that reaches every element family the reader writes, every
// prefix of each file and each file with one byte deleted, so the
// sanitized run of this program meets every exit of the reader. Each read
// is made over a heap that was just filled with a pattern and given back,
// so a block byte the reader leaves unwritten shows as a difference from
// the first read. Negative controls: a changed byte is seen by the
// comparison, a damaged drawing is refused by adopt.
constexpr std::array<std::string_view, 7> robustness_corpus{{
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' width='48' height='48'>"
    "<rect x='2' y='3' width='10' height='5' rx='1' fill='#ff0000'/>"
    "<circle cx='12' cy='12' r='4' fill='none' stroke='blue' stroke-width='2' stroke-dasharray='1 2'/>"
    "<ellipse cx='3' cy='4' rx='2' ry='1'/><path d='M0 0 L 10 0 Q 12 4 10 10 C 8 12 2 12 0 10 A 3 3 0 0 1 0 0 Z'"
    " fill-rule='evenodd' fill='rgb(0, 128, 0)'/><line x1='0' y1='0' x2='5' y2='5' stroke='black'"
    " stroke-linecap='round' stroke-linejoin='bevel'/><polyline points='0,0 4,0 4,4'/>"
    "<polygon points='0,0 4,0 4,4'/></svg>",
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
    "<style>.a{fill:#00ff00} #b{fill:#0000ff} rect{fill:#111111} g > rect{fill:red} @media x{a{}}</style>"
    "<g fill='#ffffff' transform='translate(1 2) rotate(30) scale(2)'><rect class='a' width='1' height='1'/>"
    "<rect id='b' class='a' width='1' height='1'/><rect class='a' style='fill:#123456;opacity:.5' width='1'"
    " height='1'/></g></svg>",
    "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' viewBox='0 0 10 10'>"
    "<defs><path id='p' d='M0 0 H 4 V 4 Z' fill='currentColor'/><symbol id='s' viewBox='0 0 2 2'>"
    "<rect width='2' height='2'/></symbol></defs><use href='#p'/><use xlink:href='#p' x='5'"
    " style='color:#ff0000'/><use href='#s' width='4' height='4'/>"
    "<rect width='1' height='1' fill='var(--accent, #3366cc)'/></svg>",
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
    "<linearGradient id='base'><stop offset='0' stop-color='#ff0000'/><stop offset='100%' stop-color='#0000ff'"
    " stop-opacity='0.5'/></linearGradient><linearGradient id='g' href='#base' x2='0' y2='1'"
    " spreadMethod='repeat'/><radialGradient id='r' cx='.5' cy='.5' r='.5' href='#base'/>"
    "<rect x='2' y='2' width='4' height='8' fill='url(#g)'/><circle r='3' fill='url(#r)'"
    " stroke='url(#g)'/></svg>",
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
    "<clipPath id='c'><circle cx='5' cy='5' r='3'/><rect width='2' height='2'/></clipPath>"
    "<g clip-path='url(#c)' opacity='0.5'><rect width='10' height='10'/></g>"
    "<rect width='3' height='3' fill='red' stroke='blue' opacity='0.25'/>"
    "<text x='1' y='2'>dropped</text><image href='a.png'/></svg>",
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'>"
    "<mask id='m'><rect width='10' height='5' fill='white'/></mask>"
    "<mask id='a' mask-type='alpha' maskUnits='userSpaceOnUse' x='1' y='1' width='8' height='8'>"
    "<circle cx='5' cy='5' r='4' fill='black' mask='url(#m)'/></mask>"
    "<rect width='10' height='10' fill='red' mask='url(#m)'/>"
    "<g mask='url(#a)'><rect width='10' height='10' fill='blue'/></g></svg>",
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='-1e30 0 1e39 10'><path d='M1e38 0 L 3e38 1 l 1e-45 0"
    " h 1e400 z'/><rect width='-1' height='nan'/><circle r='1e39'/></svg>",
}};

// Fills and gives back blocks of the sizes a read of `text` takes, so the
// next read is likely handed memory holding the pattern, not zeros.
void dirty_heap(const std::size_t bytes, const std::byte pattern) {
    std::vector<std::unique_ptr<std::byte[]>> blocks;
    for (std::size_t size = 64U; size <= bytes * 8U + 4096U; size *= 2U) {
        std::unique_ptr<std::byte[]> block(new std::byte[size]);
        std::memset(block.get(), std::to_integer<int>(pattern), size);
        blocks.push_back(std::move(block));
    }
}

std::vector<std::byte> drawing_copy(const stx_svg::OwnedDrawing& owned) {
    const std::span<const std::byte> bytes = owned.drawing().bytes();
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

// One read's verdict: refused by name, or a drawing that reopens.
bool refused_or_valid(const stx_svg::OwnedDrawing& owned) {
    if (!owned.succeeded()) return owned.failure().error != stx_svg::ReadError::internal;
    if (!owned.drawing().valid()) return false;
    stx_svg::OpenError error = stx_svg::OpenError::none;
    const stx_svg::OwnedDrawing reopened = stx_svg::OwnedDrawing::adopt(owned.drawing().bytes(), error);
    const bool result = error == stx_svg::OpenError::none && reopened.drawing().valid();
    return result;
}

// Reads `text` twice over differently dirtied heaps; the verdicts and the
// drawing bytes must match, and the verdict must be refused-or-valid.
bool read_is_stable(const std::string_view text, const stx_svg::Limits& limits) {
    dirty_heap(text.size(), std::byte{0x00});
    const stx_svg::OwnedDrawing first = read(text, limits);
    const std::vector<std::byte> first_bytes = drawing_copy(first);
    const stx_svg::ReadError first_error = first.failure().error;
    const bool first_sound = refused_or_valid(first);
    dirty_heap(text.size(), std::byte{0xCD});
    const stx_svg::OwnedDrawing second = read(text, limits);
    const bool same = second.failure().error == first_error && drawing_copy(second) == first_bytes;
    const bool result = first_sound && refused_or_valid(second) && same;
    return result;
}

void test_every_input_refused_or_valid() {
    // Negative controls first.
    const std::string_view control = robustness_corpus[0];
    const stx_svg::OwnedDrawing owned = read(control);
    CHECK(owned.succeeded() && refused_or_valid(owned));
    std::vector<std::byte> changed = drawing_copy(owned);
    CHECK(!changed.empty());
    if (!changed.empty()) {
        changed.back() ^= std::byte{1};
        CHECK(changed != drawing_copy(owned));
        stx_svg::DrawingHeader header{};
        std::memcpy(&header, changed.data(), sizeof(header));
        changed[header.tables[static_cast<std::size_t>(stx_svg::Table::verbs)].offset] = std::byte{9};
        stx_svg::OpenError error = stx_svg::OpenError::none;
        const stx_svg::OwnedDrawing damaged = stx_svg::OwnedDrawing::adopt(changed, error);
        CHECK(error != stx_svg::OpenError::none && !damaged.drawing().valid());
    }
    const stx_svg::Limits defaults{};
    const stx_svg::Limits icons = stx_svg::icon_limits();
    std::string edited;
    for (std::size_t index = 0U; index < robustness_corpus.size(); ++index) {
        const std::string_view text = robustness_corpus[index];
        // The last file holds values past float's range: refused or skipped,
        // either is sound; the others must read.
        if (index + 1U < robustness_corpus.size()) CHECK(read(text).succeeded());
        CHECK(read_is_stable(text, defaults));
        CHECK(read_is_stable(text, icons));
        for (std::size_t length = 0U; length < text.size(); ++length) {
            if (!read_is_stable(text.substr(0U, length), defaults)) {
                std::fprintf(stderr, "svg_reader_tests: prefix of %zu bytes is unstable or unsound\n", length);
                CHECK(false);
            }
        }
        for (std::size_t at = 0U; at < text.size(); ++at) {
            edited.assign(text.data(), at);
            edited.append(text.data() + at + 1U, text.size() - at - 1U);
            if (!read_is_stable(edited, defaults)) {
                std::fprintf(stderr, "svg_reader_tests: deletion at %zu is unstable or unsound\n", at);
                CHECK(false);
            }
        }
    }
}

// The cross-architecture class: a drawing's bytes are the same on every
// architecture and C library (owner rule: numerics bit-identical, the model
// is stxlib::math). Number parsing, float narrowing, arc flattening and the
// ramps all feed the bytes, so one FNV-1a digest per corpus file, recorded
// once from this reader and checked in (tests/svg_corpus_digests.txt),
// gates every other host. `--record FILE` writes the digests; `--digests
// FILE` compares. Negative control: a digest differs for a changed byte.
std::uint64_t fnv1a(const std::span<const std::byte> bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const std::byte value : bytes) {
        hash ^= std::to_integer<std::uint64_t>(value);
        hash *= 1099511628211ULL;
    }
    return hash;
}

int corpus_digests(const char* const mode, const char* const path) {
    const bool record = std::strcmp(mode, "--record") == 0;
    std::vector<std::byte> control(4U, std::byte{0});
    const std::uint64_t before = fnv1a(control);
    control[2] = std::byte{1};
    if (fnv1a(control) == before) {
        std::fprintf(stderr, "svg_reader_tests: control: a changed byte keeps its digest\n");
        return 1;
    }
    std::FILE* const file = std::fopen(path, record ? "wb" : "rb");
    if (file == nullptr) {
        std::fprintf(stderr, "svg_reader_tests: cannot open %s\n", path);
        return 1;
    }
    int mismatches = 0;
    for (std::size_t index = 0U; index < robustness_corpus.size(); ++index) {
        const stx_svg::OwnedDrawing owned = read(robustness_corpus[index]);
        const std::uint64_t digest = owned.succeeded() ? fnv1a(owned.drawing().bytes()) : 0U;
        if (record) {
            std::fprintf(file, "%zu %016llx\n", index, static_cast<unsigned long long>(digest));
            continue;
        }
        std::size_t recorded_index = 0U;
        unsigned long long recorded = 0U;
        if (std::fscanf(file, "%zu %llx", &recorded_index, &recorded) != 2 || recorded_index != index) {
            std::fprintf(stderr, "svg_reader_tests: %s has no digest for file %zu\n", path, index);
            ++mismatches;
            break;
        }
        if (recorded != static_cast<unsigned long long>(digest)) {
            std::fprintf(stderr, "svg_reader_tests: file %zu reads to %016llx, recorded %016llx\n", index,
                         static_cast<unsigned long long>(digest), recorded);
            ++mismatches;
        }
    }
    std::fclose(file);
    if (mismatches != 0) return 1;
    std::printf("svg_reader_tests: corpus digests %s\n", record ? "recorded" : "match");
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 3) return corpus_digests(argv[1], argv[2]);
    test_move_leaves_source_empty();
    test_text_and_selection();
    test_text_layout();
    test_text_rest();
    test_text_walks_agree();
    test_text_selection_is_independent();
    test_selection_is_independent_of_the_rest();
    test_masks();
    test_mask_uses_refused();
    test_work_block_follows_revisits();
    test_shapes();
    test_cascade();
    test_use_and_slots();
    test_gradient();
    test_clip_and_groups();
    test_refusals();
    test_path_errors();
    test_validation_and_pack();
    test_frame_map();
    test_every_input_refused_or_valid();
    if (failures != 0) {
        std::fprintf(stderr, "svg_reader_tests: %d failures\n", failures);
        return 1;
    }
    std::printf("svg_reader_tests: passed\n");
    return 0;
}
