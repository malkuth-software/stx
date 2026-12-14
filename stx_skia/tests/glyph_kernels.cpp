// stx_skia's glyph run blend (include/stx_skia/glyph_kernels.hpp) against
// what it stands in for: GUI.Forms' old painter, which lays a run's pieces
// into one plane over their union (glyph_run_raster.cpp's composite_pieces:
// a pixel that has p and gets c becomes c + p * (255 - c) / 255, in piece
// order) and blends the plane with blend_coverage. The kernel must give the
// same bytes without the plane, exactly.
//
// Runs of one piece, of pieces apart, of pieces meeting (their columns
// overlapping) and of pieces stacked (sharing rows and columns), in
// translucent and opaque colours, over a random premultiplied background on
// a target that keeps alpha and on an opaque one, under whole-pixel,
// fractional and rounded clips; pieces partly or wholly off the target.
// Refusals (a row buffer too short where pieces share rows, a piece whose
// bytes do not hold its rows) leave the target as it was. GUI.Forms' kernel
// lab proves the same against the old painter's composite
// (gui_forms_tests lab/kernel_lab/glyph_proof).

#include "stx_skia/glyph_kernels.hpp"

#include "differential_corpus.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace blit = stx_skia::blit;
namespace glyph = stx_skia::glyph;

namespace {

constexpr std::uint32_t surface_width = 96U;
constexpr std::uint32_t surface_height = 48U;
constexpr std::size_t surface_row_bytes = static_cast<std::size_t>(surface_width) * 4U + 16U;
constexpr std::size_t surface_bytes = surface_row_bytes * surface_height;
constexpr std::size_t cases = 2000U;

struct Piece final {
    std::vector<std::uint8_t> bytes;
    glyph::CoveragePiece view{};
};

// The old painter's way: the plane, then one blend.
void reference_blend(const blit::BlitTarget& target, const blit::BlitClip& clip, const std::vector<Piece>& pieces,
                     const blit::StraightColour colour) {
    std::int64_t left = INT64_MAX;
    std::int64_t top = INT64_MAX;
    std::int64_t right = INT64_MIN;
    std::int64_t bottom = INT64_MIN;
    for (const Piece& piece : pieces) {
        left = std::min(left, piece.view.left);
        top = std::min(top, piece.view.top);
        right = std::max(right, piece.view.left + static_cast<std::int64_t>(piece.view.width));
        bottom = std::max(bottom, piece.view.top + static_cast<std::int64_t>(piece.view.height));
    }
    const std::uint32_t width = static_cast<std::uint32_t>(right - left);
    const std::uint32_t height = static_cast<std::uint32_t>(bottom - top);
    std::vector<std::uint8_t> plane(static_cast<std::size_t>(width) * height, 0U);
    for (const Piece& piece : pieces) {
        for (std::uint32_t row = 0U; row < piece.view.height; ++row) {
            for (std::uint32_t column = 0U; column < piece.view.width; ++column) {
                const std::uint32_t coverage = piece.view.pixels[static_cast<std::size_t>(row) * piece.view.row_bytes + column];
                std::uint8_t& previous =
                    plane[static_cast<std::size_t>(piece.view.top - top + row) * width +
                          static_cast<std::size_t>(piece.view.left - left + column)];
                previous = static_cast<std::uint8_t>(coverage + previous * (255U - coverage) / 255U);
            }
        }
    }
    blit::CoverageRow row{};
    row.coverage = blit::CoverageSource{std::span<const std::uint8_t>(plane.data(), plane.size()), width, height, width,
                                        left, top};
    row.colour = colour;
    static_cast<void>(blit::blend_coverage(target, clip, std::span<const blit::CoverageRow>(&row, 1U)));
}

void make_piece(corpus::Sequence& sequence, Piece& piece, const std::int64_t left, const std::int64_t top) {
    const std::uint32_t width = 1U + static_cast<std::uint32_t>(sequence.pick(40U));
    const std::uint32_t height = 1U + static_cast<std::uint32_t>(sequence.pick(30U));
    const std::size_t row_bytes = width + sequence.pick(3U);
    piece.bytes.resize(row_bytes * height);
    for (std::uint8_t& byte : piece.bytes) {
        const std::size_t kind = sequence.pick(4U);
        byte = kind == 0U ? 0U : kind == 1U ? 255U : static_cast<std::uint8_t>(sequence.next());
    }
    piece.view = glyph::CoveragePiece{std::span<const std::uint8_t>(piece.bytes.data(), piece.bytes.size()), width,
                                      height, row_bytes, left, top};
}

std::optional<blit::BlitClip> make_clip(corpus::Sequence& sequence) {
    blit::ClipShape shape{};
    switch (sequence.pick(3U)) {
    case 0U:
        return blit::clip_of_pixels(blit::PixelRect{0, 0, surface_width, surface_height});
    case 1U:
        shape.rect = blit::ClipArea{static_cast<double>(sequence.pick(400U)) / 16.0,
                                    static_cast<double>(sequence.pick(200U)) / 16.0,
                                    20.0 + static_cast<double>(sequence.pick(800U)) / 16.0,
                                    10.0 + static_cast<double>(sequence.pick(400U)) / 16.0};
        return blit::clip_of_shape(shape);
    default:
        shape.rect = blit::ClipArea{0.0, 0.0, static_cast<double>(surface_width), static_cast<double>(surface_height)};
        shape.rounded = blit::RoundedClipArea{blit::ClipArea{4.0, 3.0, 70.0, 36.0},
                                              static_cast<double>(sequence.pick(16U))};
        return blit::clip_of_shape(shape);
    }
}

bool check_runs(corpus::Sequence& sequence) {
    std::vector<std::uint8_t> background(surface_bytes);
    for (std::size_t index = 0U; index + 3U < background.size(); index += 4U) {
        const std::uint32_t alpha = sequence.pick(3U) == 0U ? 255U : sequence.next() & 0xFFU;
        for (std::size_t channel = 0U; channel < 3U; ++channel) {
            background[index + channel] = static_cast<std::uint8_t>(alpha == 0U ? 0U : sequence.pick(alpha + 1U));
        }
        background[index + 3U] = static_cast<std::uint8_t>(alpha);
    }
    std::vector<std::uint8_t> row(surface_width * 2U);
    for (std::size_t index = 0U; index < cases; ++index) {
        const std::size_t layout = sequence.pick(4U);  // one, apart, meeting, stacked
        const std::size_t count = layout == 0U ? 1U : 2U + sequence.pick(4U);
        std::vector<Piece> pieces(count);
        std::int64_t x = static_cast<std::int64_t>(sequence.pick(surface_width)) - 16;
        const std::int64_t y = static_cast<std::int64_t>(sequence.pick(surface_height)) - 12;
        for (Piece& piece : pieces) {
            make_piece(sequence, piece, x, layout == 3U ? y + static_cast<std::int64_t>(sequence.pick(8U)) : y);
            const std::int64_t width = static_cast<std::int64_t>(piece.view.width);
            x += layout == 1U   ? width + 1 + static_cast<std::int64_t>(sequence.pick(4U))
                 : layout == 2U ? width - static_cast<std::int64_t>(sequence.pick(static_cast<std::size_t>(std::min<std::int64_t>(width, 6))))
                                : static_cast<std::int64_t>(sequence.pick(8U)) - 4;
        }
        const blit::StraightColour colour{static_cast<std::uint8_t>(sequence.next()),
                                          static_cast<std::uint8_t>(sequence.next()),
                                          static_cast<std::uint8_t>(sequence.next()),
                                          sequence.pick(2U) == 0U ? std::uint8_t{255}
                                                                  : static_cast<std::uint8_t>(sequence.next())};
        const std::optional<blit::BlitClip> clip = make_clip(sequence);
        if (!clip) continue;
        std::vector<glyph::CoveragePiece> views;
        for (const Piece& piece : pieces) views.push_back(piece.view);
        for (const bool opaque : {false, true}) {
            std::vector<std::uint8_t> drawn = background;
            std::vector<std::uint8_t> expected = background;
            const blit::BlitTarget target{drawn.data(), surface_row_bytes, surface_width, surface_height, opaque};
            const blit::BlitTarget reference{expected.data(), surface_row_bytes, surface_width, surface_height, opaque};
            const blit::BlitStatus status = glyph::blend_run(target, *clip, views, colour, row);
            reference_blend(reference, *clip, pieces, colour);
            if (status != blit::BlitStatus::success || drawn != expected) {
                std::size_t at = 0U;
                while (at < drawn.size() && drawn[at] == expected[at]) ++at;
                std::printf("glyph run case %zu (layout %zu, %zu pieces, opaque %d): status %d, byte %zu is %u, "
                            "reference %u\n",
                            index, layout, count, opaque ? 1 : 0, static_cast<int>(status), at,
                            at < drawn.size() ? drawn[at] : 0U, at < expected.size() ? expected[at] : 0U);
                return false;
            }
        }
    }
    return true;
}

bool check_refusals(corpus::Sequence& sequence) {
    std::vector<std::uint8_t> pixels(surface_bytes, 0x5AU);
    const std::vector<std::uint8_t> untouched = pixels;
    const blit::BlitTarget target{pixels.data(), surface_row_bytes, surface_width, surface_height, false};
    const blit::BlitClip clip = blit::clip_of_pixels(blit::PixelRect{0, 0, surface_width, surface_height});
    // Two 10 x 6 pieces sharing five rows.
    std::array<Piece, 2> pieces{};
    for (std::size_t index = 0U; index < pieces.size(); ++index) {
        pieces[index].bytes.assign(60U, static_cast<std::uint8_t>(sequence.next()));
        pieces[index].view = glyph::CoveragePiece{std::span<const std::uint8_t>(pieces[index].bytes.data(), 60U), 10U, 6U,
                                                  10U, 4 + static_cast<std::int64_t>(index) * 3,
                                                  4 + static_cast<std::int64_t>(index)};
    }
    std::vector<glyph::CoveragePiece> views{pieces[0].view, pieces[1].view};
    std::vector<std::uint8_t> short_row(1U);
    bool refused = true;
    if (glyph::blend_run(target, clip, views, blit::StraightColour{1, 2, 3, 255}, short_row) !=
            blit::BlitStatus::invalid_geometry ||
        pixels != untouched) {
        std::puts("glyph run: a row buffer too short was not refused whole");
        refused = false;
    }
    std::vector<std::uint8_t> row(surface_width * 2U);
    views[1].pixels = views[1].pixels.first(59U);
    if (glyph::blend_run(target, clip, views, blit::StraightColour{1, 2, 3, 255}, row) !=
            blit::BlitStatus::invalid_geometry ||
        pixels != untouched) {
        std::puts("glyph run: a piece short of its rows was not refused whole");
        refused = false;
    }
    views[1] = pieces[1].view;
    views[1].row_bytes = std::numeric_limits<std::size_t>::max();
    const blit::StraightColour ink{1, 2, 3, 255};
    if (glyph::blend_run(target, clip, views, ink, row) != blit::BlitStatus::invalid_geometry ||
        pixels != untouched) return false;
    views[1] = pieces[1].view;
    views[1].top = std::numeric_limits<std::int64_t>::min();
    if (glyph::blend_run(target, clip, views, ink, row) != blit::BlitStatus::invalid_geometry ||
        pixels != untouched) return false;
    // No scratch is needed across an empty gap, even at the origin limits.
    views[1].top = static_cast<std::int64_t>(blit::coordinate_limit);
    views[0].top = -views[1].top;
    if (glyph::blend_run(target, clip, views, ink, {}) != blit::BlitStatus::success ||
        pixels != untouched) return false;
    return refused;
}

} // namespace

int main() {
    corpus::Sequence sequence;
    const bool passed = check_refusals(sequence) && check_runs(sequence);
    if (!passed) return 1;
    std::puts("glyph runs: every case matches the plane and its blend, every refusal leaves the target");
    return 0;
}
