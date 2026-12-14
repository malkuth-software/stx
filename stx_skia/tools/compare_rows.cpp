// Compile the pinned sources a second time with renamed entry points.
// Both implementations share the blitter, inputs and floating-point flags.
#include "stx_skia/glyph_kernels.hpp"
#include "stx_skia/gradient_kernels.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace stx_skia::gradient {
blit::BlitStatus original_fill(const blit::BlitTarget&, const blit::BlitClip&,
                               std::span<const GradientRow>) noexcept;
}
namespace stx_skia::glyph {
blit::BlitStatus original_run(const blit::BlitTarget&, const blit::BlitClip&, std::span<const CoveragePiece>,
                              blit::StraightColour, std::span<std::uint8_t>) noexcept;
}

namespace {
namespace b = stx_skia::blit;
namespace g = stx_skia::gradient;
namespace t = stx_skia::glyph;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
struct Fill final {
    g::GradientRow row{};
    b::BlitClip clip{};
    b::BlitStatus draw(const b::BlitTarget& target, bool original) const {
        const std::span<const g::GradientRow> rows(&row, 1);
        const b::BlitStatus status = original ? g::original_fill(target, clip, rows) : g::fill_gradient(target, clip, rows);
        return status;
    }
};
struct Text final {
    std::vector<t::CoveragePiece> pieces{};
    b::BlitClip clip{};
    Bytes scratch{};
    b::BlitStatus draw(const b::BlitTarget& target, bool original) {
        const b::StraightColour ink{29, 101, 197, 223};
        const b::BlitStatus status = original ? t::original_run(target, clip, pieces, ink, scratch)
                                            : t::blend_run(target, clip, pieces, ink, scratch);
        return status;
    }
};
template <typename Case>
double time_draw(Case& sample, b::BlitTarget target, bool original, unsigned repeats) {
    const Clock::time_point start = Clock::now();
    for (unsigned i = 0; i < repeats; ++i) {
        if (sample.draw(target, original) != b::BlitStatus::success) { std::abort(); }
    }
    const double ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
    return ns / repeats;
}
template <typename Case>
void measure(Case& sample, const char* label, std::uint32_t width, std::uint32_t height, bool opaque) {
    const std::size_t stride = width * 4U + 12U;
    Bytes baseline(stride * height, 117);
    Bytes candidate = baseline;
    const b::BlitTarget first{baseline.data(), stride, width, height, opaque};
    const b::BlitTarget second{candidate.data(), stride, width, height, opaque};
    if (sample.draw(first, true) != b::BlitStatus::success || sample.draw(second, false) != b::BlitStatus::success ||
        baseline != candidate) {
        std::fprintf(stderr, "mismatch %s %u %u\n", label, width, height);
        std::abort();
    }
    const unsigned repeats = std::max(2U, 120000U / (width * height));
    std::array<double, 11> old_times{};
    std::array<double, 11> new_times{};
    // Warm both paths before measuring, then alternate order.
    time_draw(sample, first, true, repeats);
    time_draw(sample, second, false, repeats);
    for (unsigned i = 0; i < old_times.size(); ++i) {
        if (i % 2U == 0) {
            old_times[i] = time_draw(sample, first, true, repeats);
            new_times[i] = time_draw(sample, second, false, repeats);
        } else {
            new_times[i] = time_draw(sample, second, false, repeats);
            old_times[i] = time_draw(sample, first, true, repeats);
        }
        if (baseline != candidate) { std::abort(); }
    }
    std::sort(old_times.begin(), old_times.end());
    std::sort(new_times.begin(), new_times.end());
    std::printf("%s,%u,%u,%d,%.2f,%.2f,%.3f\n", label, width, height, static_cast<int>(opaque),
                old_times[5], new_times[5], old_times[5] / new_times[5]);
}
void gradients(std::uint32_t width, std::uint32_t height, bool opaque) {
    const std::array<float, 3> stops{0.0F, 0.35F, 1.0F};
    std::array<std::uint32_t, 130> colours{};
    Fill sample{};
    g::GradientRow& row = sample.row;
    row.ramp = g::Ramp{stops, colours};
    row.area = b::PixelRect{0, 0, width, height};
    sample.clip = b::clip_of_pixels(row.area);
    row.field.ux = 1.0 / width;
    row.field.vy = 1.0 / height;
    for (std::size_t i = 0; i < colours.size(); ++i) {
        colours[i] = 0xff004122U + (static_cast<std::uint32_t>(i) << 16U);
    }
    measure(sample, "horizontal", width, height, opaque);
    for (std::uint32_t& colour : colours) { colour &= 0x9fffffffU; }
    measure(sample, "horizontal_alpha", width, height, opaque);
    const std::array<std::uint32_t, 130> saved = colours;
    for (std::size_t i = 0; i < colours.size(); ++i) {
        if (i % 5U == 0U) { colours[i] = 0U; }
        if (i % 7U == 0U) { colours[i] |= 0xff000000U; }
    }
    measure(sample, "mixed", width, height, opaque);
    colours.fill(0U);
    measure(sample, "transparent", width, height, opaque);
    colours = saved;
    row.field.ux = 0;
    row.field.uy = 1.0 / height;
    row.field.vx = 1.0 / width;
    measure(sample, "vertical", width, height, opaque);
    row.field.ux = 0.5 / width;
    row.field.uy *= 0.5;
    measure(sample, "diagonal", width, height, opaque);
    row.field.shape = g::Shape::radial;
    measure(sample, "radial", width, height, opaque);
    row.field.shape = g::Shape::linear;
    row.field.uy = 0;
    Bytes mask(width * height, 149);
    row.coverage = b::CoverageSource{mask, width, height, width, 0, 0};
    measure(sample, "masked", width, height, opaque);
}
void glyphs(std::uint32_t width, std::uint32_t height, bool opaque) {
    Bytes mask(width * height);
    for (std::size_t i = 0; i < mask.size(); ++i) {
        mask[i] = static_cast<std::uint8_t>((i * 71U) % 256U);
    }
    Text text{};
    text.clip = b::clip_of_pixels(b::PixelRect{0, 0, width, height});
    text.scratch.resize(width);
    text.pieces.push_back(t::CoveragePiece{mask, width, height, width, 0, 0});
    measure(text, "single", width, height, opaque);
    text.pieces.push_back(text.pieces.front());
    measure(text, "overlap", width, height, opaque);
    text.pieces.clear();
    for (std::uint32_t i = 0; i < 4; ++i) {
        text.pieces.push_back(t::CoveragePiece{mask, width / 4U, height, width, i * (width / 4U), 0});
    }
    measure(text, "adjacent", width, height, opaque);
    text.pieces.clear();
    for (std::uint32_t i = 0; i < 4; ++i) {
        text.pieces.push_back(t::CoveragePiece{mask, width, height / 5U, width, 0, i * (height / 4U)});
    }
    measure(text, "bands", width, height, opaque);
}
} // namespace
int main() {
    std::puts("case,width,height,opaque,baseline_ns,candidate_ns,speedup");
    for (const bool opaque : {true, false}) {
        gradients(17, 2, opaque);
        gradients(257, 39, opaque);
        gradients(1920, 128, opaque);
        glyphs(23, 15, opaque);
        glyphs(257, 32, opaque);
        glyphs(1024, 64, opaque);
    }
}
