// Tests of the SVG reader (include/stx_svg/reader.hpp), the drawing
// (drawing.hpp) and the pack (pack.hpp): shapes and their paths, the
// cascade (attributes, <style> rules, the style attribute), use instancing,
// slots for currentColor and var(), gradients and their ramps, clips,
// groups for opacity, diagnostics, every named refusal a small file can
// reach, validation of a damaged block, and a pack's round trip.

#include "stx_svg/pack.hpp"
#include "stx_svg/reader.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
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

int main() {
    test_text_and_selection();
    test_masks();
    test_shapes();
    test_cascade();
    test_use_and_slots();
    test_gradient();
    test_clip_and_groups();
    test_refusals();
    test_path_errors();
    test_validation_and_pack();
    test_frame_map();
    if (failures != 0) {
        std::fprintf(stderr, "svg_reader_tests: %d failures\n", failures);
        return 1;
    }
    std::printf("svg_reader_tests: passed\n");
    return 0;
}
