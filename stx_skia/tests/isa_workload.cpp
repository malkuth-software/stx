// The recorded paint workload for the instruction-set comparison (docs/ISA_PROFILES.md).
//
// Twelve cases draw what GUI.Forms' paint profile spends its time on: clears, opaque and
// translucent rectangle fills, antialiased rounded rectangles, strokes, two- and three-stop
// gradients, image copies, images scaled with linear and with nearest sampling, tinted A8
// masks (text-like coverage), clipped draws and antialiased paths. Each case draws into a
// fresh BGRA premultiplied surface (the format GUI.Forms renders in) and, separately, again
// with the raster pipeline forced to its high-precision stages, so the SIMD profiles'
// low-precision stages and their high-precision stages can each be compared with the scalar
// profile, which has only high precision. Both runs force the raster pipeline: BGRA is Skia's
// N32 (SK_R32_SHIFT=16, SK2), so without it most cases would take the legacy N32 blitters,
// which the precision switch does not reach and blitters.raw already covers.
//
//   stx_skia_isa_workload_tests <default.raw> <highp.raw>
//       draws every case at 320x200 and writes each case's pixels: a 32-byte name, the width
//       and height as little-endian uint32, then the rows without padding. Padding bytes of the
//       surface must stay untouched.
//   stx_skia_isa_workload_tests --benchmark
//       draws every case at 1280x800 and prints one CSV row per case and precision: the median
//       of the per-frame times in nanoseconds and the number of frames timed.
//   stx_skia_isa_workload_tests <default.raw> <highp.raw> <legacy.raw>
//       also writes a third recording with the raster pipeline not forced, so the legacy N32
//       row and mask blitters draw the cases they take.
//   stx_skia_isa_workload_tests [--dispatch] --blitters
//       times, at 1280x800, the cases GUI.Forms' painter now draws with stx_skia's shared
//       composite (blit_kernels.hpp, generator_kernels.hpp): opaque and translucent rectangle
//       fills (store, blend_colour), antialiased rounded rectangles (snapped to whole pixels as
//       the painter snaps them, and not) and paths (their coverage
//       generated, then blend_coverage). Each is drawn twice over the same geometry: by Skia's
//       own blitter choice (the raster pipeline not forced: the legacy N32 blitters a canvas
//       takes) and by the kernels, a frame of each in turn. One CSV row per case: each route's
//       median frame time in nanoseconds, the median of the pairs' ratios (kernels over
//       legacy) and the pairs timed.
//   stx_skia_isa_workload_tests --dispatch <recordings...> | --dispatch --benchmark
//       the same, after SkGraphics::Init() has installed the kernels of the selected SIMD tier
//       and path (include/stx_skia/simd.hpp; STX_SIMD_LEVEL and STX_SIMD_PATH choose them).
//       The level and the path are printed to standard error, each on its own line, as
//       "level=<name>" and "path=<name>". Without --dispatch every run uses the build's
//       baseline intrinsics, which the profile corpora compare.
//   stx_skia_isa_workload_tests --compare <bounds> <label> <a.raw> <b.raw>
//       compares two recordings case by case and prints, per case, the pixels that differ and
//       the largest channel difference. <bounds> (tests/simd_tier_bounds.txt,
//       tests/simd_path_bounds.txt) states per label and case the largest difference allowed,
//       optionally on one architecture only; exits 1 if a case exceeds its bound or differs
//       without one, 2 if a file cannot be read.

#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkGraphics.h"
#include "include/core/SkImage.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkRRect.h"
#include "include/core/SkSurface.h"
#include "include/effects/SkGradient.h"
#include "gradient_result.hpp"
#include "stx_skia/blit_kernels.hpp"
#include "stx_skia/generator_kernels.hpp"
#include "stx_skia/simd.hpp"
#include "src/core/SkOpts.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <vector>

extern bool gForceHighPrecisionRasterPipeline;
extern bool gSkForceRasterPipelineBlitter;

namespace {

constexpr std::size_t name_bytes = 32;
constexpr std::size_t row_padding = 32;
constexpr std::uint8_t padding_value = 0xA5U;

// Shared inputs, built once per process: an opaque and a translucent 256x256 image, and an
// A8 sheet of sixteen 12x16 glyph-like coverage cells.
struct Inputs {
    sk_sp<SkImage> opaque_image;
    sk_sp<SkImage> translucent_image;
    sk_sp<SkImage> glyphs;
};

struct Frame {
    float width = 0;
    float height = 0;
};

sk_sp<SkImage> make_image(std::uint8_t alpha) {
    constexpr int side = 256;
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(side) * side);
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const std::uint32_t r = static_cast<std::uint32_t>((x * 7 + y * 3) & 0xFF);
            const std::uint32_t g = static_cast<std::uint32_t>((x ^ y) & 0xFF);
            const std::uint32_t b = static_cast<std::uint32_t>((y * 5 + (x >> 2)) & 0xFF);
            // Premultiplied: every channel is scaled by alpha, rounding down.
            const std::uint32_t pr = r * alpha / 255U;
            const std::uint32_t pg = g * alpha / 255U;
            const std::uint32_t pb = b * alpha / 255U;
            pixels[static_cast<std::size_t>(y) * side + static_cast<std::size_t>(x)] =
                (static_cast<std::uint32_t>(alpha) << 24) | (pr << 16) | (pg << 8) | pb;
        }
    }
    const SkImageInfo info = SkImageInfo::Make(side, side, kBGRA_8888_SkColorType,
        kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    const sk_sp<SkData> data = SkData::MakeWithCopy(pixels.data(), pixels.size() * 4U);
    sk_sp<SkImage> image = SkImages::RasterFromData(info, data, static_cast<std::size_t>(side) * 4U);
    return image;
}

sk_sp<SkImage> make_glyphs() {
    constexpr int cell_width = 12;
    constexpr int cell_height = 16;
    constexpr int cells = 16;
    constexpr int width = cell_width * cells;
    std::vector<std::uint8_t> coverage(static_cast<std::size_t>(width) * cell_height);
    for (int cell = 0; cell < cells; ++cell) {
        for (int y = 0; y < cell_height; ++y) {
            for (int x = 0; x < cell_width; ++x) {
                // A ring whose radius and thickness vary per cell, with a linear edge ramp, so
                // every coverage level from 0 to 255 occurs.
                const float dx = static_cast<float>(x) - 5.5F;
                const float dy = static_cast<float>(y) - 7.5F;
                const float radius = 3.0F + static_cast<float>(cell % 4);
                const float thickness = 1.0F + static_cast<float>(cell / 4) * 0.5F;
                const float distance = dx * dx + dy * dy;
                const float edge = (distance - radius * radius) / (radius * 2.0F);
                const float inside = thickness - (edge < 0 ? -edge : edge);
                const float clamped = std::clamp(inside, 0.0F, 1.0F);
                coverage[static_cast<std::size_t>(y) * width + static_cast<std::size_t>(cell * cell_width + x)] =
                    static_cast<std::uint8_t>(clamped * 255.0F + 0.5F);
            }
        }
    }
    const SkImageInfo info = SkImageInfo::MakeA8(width, cell_height);
    const sk_sp<SkData> data = SkData::MakeWithCopy(coverage.data(), coverage.size());
    sk_sp<SkImage> image = SkImages::RasterFromData(info, data, static_cast<std::size_t>(width));
    return image;
}

SkColor panel_colour(int index, std::uint8_t alpha) {
    const std::uint32_t mix = static_cast<std::uint32_t>(index) * 0x9E3779B9U;
    const SkColor colour = (static_cast<std::uint32_t>(alpha) << 24) | (mix & 0x00FFFFFFU);
    return colour;
}

// The rectangle grid every fill case uses: a full-window background, twelve panels, a column
// of 37-pixel-wide buttons (the narrow rows the fill-kernel study found weakest) and a strip
// of 16x16 icons.
void fill_grid(SkCanvas& canvas, const Frame& frame, std::uint8_t alpha) {
    SkPaint paint;
    paint.setColor(panel_colour(0, alpha));
    canvas.drawRect(SkRect::MakeWH(frame.width, frame.height), paint);
    for (int i = 0; i < 12; ++i) {
        const float x = frame.width * static_cast<float>(i % 4) / 4.0F + 2.0F;
        const float y = frame.height * static_cast<float>(i / 4) / 4.0F + 2.0F;
        paint.setColor(panel_colour(i + 1, alpha));
        canvas.drawRect(SkRect::MakeXYWH(x, y, frame.width / 4.0F - 4.0F, frame.height / 4.0F - 4.0F), paint);
    }
    for (int i = 0; i < 8; ++i) {
        paint.setColor(panel_colour(i + 20, alpha));
        canvas.drawRect(SkRect::MakeXYWH(frame.width - 41.0F, static_cast<float>(i) * frame.height / 8.0F,
            37.0F, frame.height / 8.0F - 3.0F), paint);
    }
    for (int i = 0; i < 24; ++i) {
        paint.setColor(panel_colour(i + 40, alpha));
        canvas.drawRect(SkRect::MakeXYWH(4.0F + static_cast<float>(i) * 19.0F, frame.height - 20.0F, 16, 16), paint);
    }
}

void draw_clear(SkCanvas& canvas, const Frame&, const Inputs&) {
    canvas.clear(0xFF2B3036U);
}

void draw_opaque_fills(SkCanvas& canvas, const Frame& frame, const Inputs&) {
    fill_grid(canvas, frame, 0xFF);
}

void draw_translucent_fills(SkCanvas& canvas, const Frame& frame, const Inputs&) {
    canvas.clear(0xFF2B3036U);
    fill_grid(canvas, frame, 0x80);
}

void draw_rounded_rects(SkCanvas& canvas, const Frame& frame, const Inputs&) {
    canvas.clear(0xFFF0F0F0U);
    SkPaint paint;
    paint.setAntiAlias(true);
    for (int i = 0; i < 24; ++i) {
        const float x = frame.width * static_cast<float>(i % 6) / 6.0F + 3.25F;
        const float y = frame.height * static_cast<float>(i / 6) / 4.0F + 2.5F;
        SkRRect rounded;
        rounded.setRectXY(SkRect::MakeXYWH(x, y, frame.width / 6.0F - 7.5F, frame.height / 4.0F - 6.0F),
            4.0F + static_cast<float>(i % 3), 4.0F + static_cast<float>(i % 3));
        paint.setColor(panel_colour(i, i % 2 == 0 ? 0xFF : 0xB0));
        canvas.drawRRect(rounded, paint);
    }
}

void draw_strokes(SkCanvas& canvas, const Frame& frame, const Inputs&) {
    canvas.clear(0xFFFFFFFFU);
    SkPaint paint;
    paint.setStyle(SkPaint::kStroke_Style);
    for (int i = 0; i < 24; ++i) {
        const float x = frame.width * static_cast<float>(i % 6) / 6.0F + 2.5F;
        const float y = frame.height * static_cast<float>(i / 6) / 4.0F + 2.5F;
        paint.setAntiAlias(i % 2 == 1);
        paint.setStrokeWidth(i % 2 == 0 ? 0.0F : 1.5F);
        paint.setColor(panel_colour(i + 7, 0xFF));
        canvas.drawRect(SkRect::MakeXYWH(x, y, frame.width / 6.0F - 6.0F, frame.height / 4.0F - 6.0F), paint);
    }
}

void draw_gradients(SkCanvas& canvas, const Frame& frame, const Inputs&) {
    const std::array<SkColor4f, 2> two = {{{0.93F, 0.94F, 0.96F, 1}, {0.78F, 0.80F, 0.85F, 1}}};
    const std::array<float, 2> two_stops = {0, 1};
    const std::array<SkColor4f, 3> three = {{{1, 0.2F, 0.1F, 0.9F}, {0.1F, 0.8F, 0.3F, 1}, {0.2F, 0.3F, 1, 0.6F}}};
    const std::array<float, 3> three_stops = {0, 0.45F, 1};
    const SkGradient::Colors two_colours(SkSpan<const SkColor4f>(two.data(), two.size()),
        SkSpan<const float>(two_stops.data(), two_stops.size()), SkTileMode::kClamp, SkColorSpace::MakeSRGB());
    const SkGradient::Colors three_colours(SkSpan<const SkColor4f>(three.data(), three.size()),
        SkSpan<const float>(three_stops.data(), three_stops.size()), SkTileMode::kClamp, SkColorSpace::MakeSRGB());
    SkGradient::Interpolation interpolation;
    interpolation.fInPremul = SkGradient::Interpolation::InPremul::kYes;
    const SkGradient two_stop(two_colours, interpolation);
    const SkGradient three_stop(three_colours, interpolation);
    canvas.clear(0xFF2B3036U);
    SkPaint paint;
    for (int i = 0; i < 16; ++i) {
        const float x = frame.width * static_cast<float>(i % 4) / 4.0F + 2.0F;
        const float y = frame.height * static_cast<float>(i / 4) / 4.0F + 2.0F;
        const float w = frame.width / 4.0F - 4.0F;
        const float h = frame.height / 4.0F - 4.0F;
        const SkPoint points[2] = {{x, y}, {i % 2 == 0 ? x : x + w, y + h}};
        paint.setShader(shader_of(SkShaders::LinearGradient(points, i % 3 == 2 ? three_stop : two_stop)));
        canvas.drawRect(SkRect::MakeXYWH(x, y, w, h), paint);
    }
}

void draw_image_copies(SkCanvas& canvas, const Frame& frame, const Inputs& inputs) {
    canvas.clear(0xFF2B3036U);
    SkPaint translucent;
    translucent.setAlphaf(0.6F);
    for (int i = 0; i * 200 < static_cast<int>(frame.width) + 200; ++i) {
        canvas.drawImage(inputs.opaque_image.get(), static_cast<float>(i * 200 - 40), -30.0F);
        canvas.drawImage(inputs.translucent_image.get(), static_cast<float>(i * 200 - 90), frame.height / 2.0F);
        canvas.drawImage(inputs.opaque_image.get(), static_cast<float>(i * 200), frame.height / 3.0F,
            SkSamplingOptions(), &translucent);
    }
}

void draw_scaled_linear(SkCanvas& canvas, const Frame& frame, const Inputs& inputs) {
    canvas.clear(0xFF2B3036U);
    const SkSamplingOptions linear(SkFilterMode::kLinear);
    canvas.drawImageRect(inputs.opaque_image.get(),
        SkRect::MakeXYWH(3.5F, 2.25F, frame.width * 0.55F, frame.height * 0.6F), linear, nullptr);
    canvas.drawImageRect(inputs.translucent_image.get(),
        SkRect::MakeXYWH(frame.width * 0.4F, frame.height * 0.3F, frame.width * 0.57F, frame.height * 0.66F),
        linear, nullptr);
}

void draw_scaled_nearest(SkCanvas& canvas, const Frame& frame, const Inputs& inputs) {
    canvas.clear(0xFF2B3036U);
    const SkSamplingOptions nearest(SkFilterMode::kNearest);
    canvas.drawImageRect(inputs.opaque_image.get(),
        SkRect::MakeXYWH(1.0F, 1.0F, frame.width * 0.62F, frame.height * 0.7F), nearest, nullptr);
    canvas.drawImageRect(inputs.translucent_image.get(),
        SkRect::MakeXYWH(frame.width * 0.5F, frame.height * 0.25F, frame.width * 0.45F, frame.height * 0.7F),
        nearest, nullptr);
}

void draw_glyphs(SkCanvas& canvas, const Frame& frame, const Inputs& inputs) {
    canvas.clear(0xFFFFFFFFU);
    SkPaint paint;
    const int columns = static_cast<int>(frame.width) / 9;
    const int rows = static_cast<int>(frame.height) / 18;
    for (int row = 0; row < rows; ++row) {
        paint.setColor(row % 3 == 0 ? 0xFF101820U : row % 3 == 1 ? 0xFF2050C0U : 0xC0A02010U);
        for (int column = 0; column < columns; ++column) {
            const int cell = (row * 7 + column * 3) % 16;
            const SkRect source = SkRect::MakeXYWH(static_cast<float>(cell * 12), 0, 12, 16);
            const SkRect destination = SkRect::MakeXYWH(static_cast<float>(column * 9), static_cast<float>(row * 18), 12, 16);
            canvas.drawImageRect(inputs.glyphs.get(), source, destination, SkSamplingOptions(), &paint,
                SkCanvas::kStrict_SrcRectConstraint);
        }
    }
}

void draw_clipped(SkCanvas& canvas, const Frame& frame, const Inputs& inputs) {
    canvas.clear(0xFF2B3036U);
    canvas.save();
    SkRRect clip;
    clip.setRectXY(SkRect::MakeXYWH(6.5F, 5.5F, frame.width - 13.0F, frame.height - 11.0F), 14.0F, 14.0F);
    canvas.clipRRect(clip, SkClipOp::kIntersect, true);
    fill_grid(canvas, frame, 0xFF);
    draw_gradients(canvas, frame, inputs);
    canvas.restore();
}

void draw_paths(SkCanvas& canvas, const Frame& frame, const Inputs&) {
    canvas.clear(0xFFF0F0F0U);
    SkPaint paint;
    paint.setAntiAlias(true);
    for (int i = 0; i < 12; ++i) {
        const float x = frame.width * static_cast<float>(i % 4) / 4.0F;
        const float y = frame.height * static_cast<float>(i / 4) / 3.0F;
        const float w = frame.width / 4.0F;
        const float h = frame.height / 3.0F;
        SkPathBuilder path;
        path.moveTo(x + w * 0.1F, y + h * 0.8F);
        path.cubicTo(x + w * 0.2F, y - h * 0.1F, x + w * 0.9F, y + h * 0.1F, x + w * 0.85F, y + h * 0.7F);
        path.quadTo(x + w * 0.5F, y + h * 1.05F, x + w * 0.1F, y + h * 0.8F);
        path.close();
        path.addOval(SkRect::MakeXYWH(x + w * 0.3F, y + h * 0.3F, w * 0.35F, h * 0.35F));
        paint.setColor(panel_colour(i + 3, i % 2 == 0 ? 0xFF : 0x99));
        canvas.drawPath(path.detach(), paint);
    }
}

using DrawCase = void (*)(SkCanvas&, const Frame&, const Inputs&);

struct Case {
    const char* name;
    DrawCase draw;
};

constexpr std::array<Case, 12> cases = {{
    {"clear", draw_clear},
    {"opaque_fills", draw_opaque_fills},
    {"translucent_fills", draw_translucent_fills},
    {"rounded_rects", draw_rounded_rects},
    {"strokes", draw_strokes},
    {"gradients", draw_gradients},
    {"image_copies", draw_image_copies},
    {"scaled_linear", draw_scaled_linear},
    {"scaled_nearest", draw_scaled_nearest},
    {"glyph_masks", draw_glyphs},
    {"clipped", draw_clipped},
    {"paths", draw_paths},
}};

// A BGRA premultiplied surface over caller storage whose rows carry padding, so a write past a
// row's last pixel is seen.
struct Target {
    int width = 0;
    int height = 0;
    std::size_t stride = 0;
    std::vector<std::uint8_t> pixels;
    sk_sp<SkSurface> surface;
};

bool prepare(Target& target, int width, int height) {
    target.width = width;
    target.height = height;
    target.stride = static_cast<std::size_t>(width) * 4U + row_padding;
    target.pixels.assign(target.stride * static_cast<std::size_t>(height), padding_value);
    const SkImageInfo info = SkImageInfo::Make(width, height, kBGRA_8888_SkColorType,
        kPremul_SkAlphaType, SkColorSpace::MakeSRGB());
    target.surface = SkSurfaces::WrapPixels(info, target.pixels.data(), target.stride);
    return static_cast<bool>(target.surface);
}

bool padding_intact(const Target& target) {
    for (int y = 0; y < target.height; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * target.stride;
        for (std::size_t x = static_cast<std::size_t>(target.width) * 4U; x < target.stride; ++x) {
            if (target.pixels[row + x] != padding_value) return false;
        }
    }
    return true;
}

bool write_case(FILE* output, const char* name, const Target& target) {
    std::array<char, name_bytes> padded_name{};
    std::strncpy(padded_name.data(), name, name_bytes - 1U);
    const std::array<std::uint32_t, 2> size = {
        static_cast<std::uint32_t>(target.width), static_cast<std::uint32_t>(target.height)};
    if (std::fwrite(padded_name.data(), 1, name_bytes, output) != name_bytes) return false;
    // Little-endian on every host this runs on (x86-64 and arm64).
    if (std::fwrite(size.data(), sizeof(std::uint32_t), size.size(), output) != size.size()) return false;
    const std::size_t row_bytes = static_cast<std::size_t>(target.width) * 4U;
    for (int y = 0; y < target.height; ++y) {
        const std::uint8_t* row = target.pixels.data() + static_cast<std::size_t>(y) * target.stride;
        if (std::fwrite(row, 1, row_bytes, output) != row_bytes) return false;
    }
    return true;
}

// Writes the default and high-precision recordings and, when `legacy_path` is not null, a
// third with the raster pipeline not forced, so Skia's own blitter choice (the legacy N32 row
// and mask blitters) draws what it can.
int record(const char* default_path, const char* highp_path, const char* legacy_path, const Inputs& inputs) {
    constexpr int width = 320;
    constexpr int height = 200;
    const Frame frame{static_cast<float>(width), static_cast<float>(height)};
    const std::array<const char*, 3> paths = {default_path, highp_path, legacy_path};
    const std::size_t recordings = legacy_path == nullptr ? 2U : 3U;
    for (std::size_t precision = 0; precision < recordings; ++precision) {
        FILE* output = std::fopen(paths[precision], "wb");
        if (output == nullptr) return 2;
        gSkForceRasterPipelineBlitter = precision != 2U;
        gForceHighPrecisionRasterPipeline = precision == 1U;
        for (const Case& entry : cases) {
            Target target;
            if (!prepare(target, width, height)) {
                std::fclose(output);
                return 3;
            }
            SkCanvas& canvas = *(*target.surface).getCanvas();
            entry.draw(canvas, frame, inputs);
            if (canvas.getSaveCount() != 1 || !padding_intact(target) || !write_case(output, entry.name, target)) {
                std::fclose(output);
                return 4;
            }
        }
        gForceHighPrecisionRasterPipeline = false;
        gSkForceRasterPipelineBlitter = false;
        if (std::fclose(output) != 0) return 5;
    }
    std::printf("cases=%zu precisions=2%s PASS\n", cases.size(), legacy_path == nullptr ? "" : " legacy=1");
    return 0;
}

int benchmark(const Inputs& inputs) {
    constexpr int width = 1280;
    constexpr int height = 800;
    constexpr int warm_up_frames = 2;
    constexpr std::size_t minimum_frames = 5;
    constexpr double minimum_seconds = 0.2;
    const Frame frame{static_cast<float>(width), static_cast<float>(height)};
    Target target;
    if (!prepare(target, width, height)) return 3;
    SkCanvas& canvas = *(*target.surface).getCanvas();
    std::printf("case,precision,median_ns,frames\n");
    for (int precision = 0; precision < 2; ++precision) {
        gSkForceRasterPipelineBlitter = true;
        gForceHighPrecisionRasterPipeline = precision == 1;
        for (const Case& entry : cases) {
            for (int i = 0; i < warm_up_frames; ++i) entry.draw(canvas, frame, inputs);
            std::vector<double> frame_ns;
            double total_seconds = 0;
            while (frame_ns.size() < minimum_frames || total_seconds < minimum_seconds) {
                const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
                entry.draw(canvas, frame, inputs);
                const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
                const double seconds = std::chrono::duration<double>(end - start).count();
                total_seconds += seconds;
                frame_ns.push_back(seconds * 1e9);
            }
            const std::size_t middle = frame_ns.size() / 2U;
            std::nth_element(frame_ns.begin(), frame_ns.begin() + static_cast<std::ptrdiff_t>(middle), frame_ns.end());
            std::printf("%s,%s,%.0f,%zu\n", entry.name, precision == 0 ? "default" : "highp",
                frame_ns[middle], frame_ns.size());
        }
    }
    gForceHighPrecisionRasterPipeline = false;
    gSkForceRasterPipelineBlitter = false;
    if (canvas.getSaveCount() != 1 || !padding_intact(target)) return 4;
    return 0;
}

// ---- --blitters: Skia's own blitters against the shared composite ---------------------------

namespace blit = stx_skia::blit;
namespace kernels = stx_skia::kernels;

// One rectangle of fill_grid's grid (45 of them: the background, twelve panels, eight buttons
// and twenty-four icons) in its colour.
struct GridFill {
    SkRect rect{};
    SkColor colour{};
};
constexpr std::size_t grid_fill_count = 45U;

void grid_fills(const Frame& frame, const std::uint8_t alpha, std::array<GridFill, grid_fill_count>& fills) {
    std::size_t next = 0U;
    fills[next++] = GridFill{SkRect::MakeWH(frame.width, frame.height), panel_colour(0, alpha)};
    for (int i = 0; i < 12; ++i) {
        const float x = frame.width * static_cast<float>(i % 4) / 4.0F + 2.0F;
        const float y = frame.height * static_cast<float>(i / 4) / 4.0F + 2.0F;
        fills[next++] = GridFill{SkRect::MakeXYWH(x, y, frame.width / 4.0F - 4.0F, frame.height / 4.0F - 4.0F),
                                 panel_colour(i + 1, alpha)};
    }
    for (int i = 0; i < 8; ++i) {
        fills[next++] = GridFill{SkRect::MakeXYWH(frame.width - 41.0F, static_cast<float>(i) * frame.height / 8.0F,
                                                  37.0F, frame.height / 8.0F - 3.0F),
                                 panel_colour(i + 20, alpha)};
    }
    for (int i = 0; i < 24; ++i) {
        fills[next++] = GridFill{SkRect::MakeXYWH(4.0F + static_cast<float>(i) * 19.0F, frame.height - 20.0F, 16, 16),
                                 panel_colour(i + 40, alpha)};
    }
}

// draw_rounded_rects' shapes; `snapped`, their bounds rounded to whole
// pixels, as GUI.Forms' painter snaps a rounded rectangle's bounds.
struct RoundedFill {
    SkRRect shape{};
    SkColor colour{};
};
constexpr std::size_t rounded_fill_count = 24U;

void rounded_fills(const Frame& frame, const bool snapped, std::array<RoundedFill, rounded_fill_count>& fills) {
    for (int i = 0; i < 24; ++i) {
        const float x = frame.width * static_cast<float>(i % 6) / 6.0F + 3.25F;
        const float y = frame.height * static_cast<float>(i / 6) / 4.0F + 2.5F;
        SkRect bounds = SkRect::MakeXYWH(x, y, frame.width / 6.0F - 7.5F, frame.height / 4.0F - 6.0F);
        if (snapped) bounds = SkRect::Make(bounds.round());
        SkRRect rounded;
        rounded.setRectXY(bounds, 4.0F + static_cast<float>(i % 3), 4.0F + static_cast<float>(i % 3));
        fills[static_cast<std::size_t>(i)] = RoundedFill{rounded, panel_colour(i, i % 2 == 0 ? 0xFF : 0xB0)};
    }
}

// draw_paths' paths.
struct PathFill {
    SkPath path{};
    SkColor colour{};
};
constexpr std::size_t path_fill_count = 12U;

void path_fills(const Frame& frame, std::array<PathFill, path_fill_count>& fills) {
    for (int i = 0; i < 12; ++i) {
        const float x = frame.width * static_cast<float>(i % 4) / 4.0F;
        const float y = frame.height * static_cast<float>(i / 4) / 3.0F;
        const float w = frame.width / 4.0F;
        const float h = frame.height / 3.0F;
        SkPathBuilder path;
        path.moveTo(x + w * 0.1F, y + h * 0.8F);
        path.cubicTo(x + w * 0.2F, y - h * 0.1F, x + w * 0.9F, y + h * 0.1F, x + w * 0.85F, y + h * 0.7F);
        path.quadTo(x + w * 0.5F, y + h * 1.05F, x + w * 0.1F, y + h * 0.8F);
        path.close();
        path.addOval(SkRect::MakeXYWH(x + w * 0.3F, y + h * 0.3F, w * 0.35F, h * 0.35F));
        fills[static_cast<std::size_t>(i)] = PathFill{path.detach(), panel_colour(i + 3, i % 2 == 0 ? 0xFF : 0x99)};
    }
}

// What one timed frame draws on: the canvas for Skia's route, the same pixels as a blit target,
// the generators' scratch, and every case's geometry, built once.
struct BlitterFrame {
    SkCanvas* canvas{};
    blit::BlitTarget target{};
    kernels::CoverageScratch scratch{};
    std::array<GridFill, grid_fill_count> opaque{};
    std::array<GridFill, grid_fill_count> translucent{};
    std::array<RoundedFill, rounded_fill_count> rounded{};
    std::array<RoundedFill, rounded_fill_count> unsnapped{};
    std::array<PathFill, path_fill_count> paths{};
};

blit::StraightColour straight_of(const SkColor colour) {
    const blit::StraightColour straight{static_cast<std::uint8_t>(SkColorGetR(colour)),
                                        static_cast<std::uint8_t>(SkColorGetG(colour)),
                                        static_cast<std::uint8_t>(SkColorGetB(colour)),
                                        static_cast<std::uint8_t>(SkColorGetA(colour))};
    return straight;
}

blit::BlitClip whole_clip(const blit::BlitTarget& target) {
    const blit::PixelRect pixels{0, 0, static_cast<std::int64_t>(target.width), static_cast<std::int64_t>(target.height)};
    return blit::clip_of_pixels(pixels);
}

// The pixels a non-antialiased fill of `rect` covers: those whose centres it holds.
blit::PixelRect centre_pixels(const SkRect& rect) {
    const SkIRect rounded = rect.round();
    const blit::PixelRect pixels{rounded.left(), rounded.top(), rounded.right(), rounded.bottom()};
    return pixels;
}

void kernel_clear(BlitterFrame& frame, const SkColor colour) {
    const blit::StoreRow row{blit::PixelRect{0, 0, static_cast<std::int64_t>(frame.target.width),
                                             static_cast<std::int64_t>(frame.target.height)},
                             blit::premultiplied_word(straight_of(colour))};
    static_cast<void>(blit::store(frame.target, whole_clip(frame.target), std::span<const blit::StoreRow>(&row, 1U)));
}

void legacy_grid(BlitterFrame& frame, const std::array<GridFill, grid_fill_count>& fills) {
    SkPaint paint;
    for (const GridFill& fill : fills) {
        paint.setColor(fill.colour);
        (*frame.canvas).drawRect(fill.rect, paint);
    }
}

void kernel_grid(BlitterFrame& frame, const std::array<GridFill, grid_fill_count>& fills) {
    const blit::BlitClip clip = whole_clip(frame.target);
    for (const GridFill& fill : fills) {
        if (SkColorGetA(fill.colour) == 0xFFU) {
            const blit::StoreRow row{centre_pixels(fill.rect), blit::premultiplied_word(straight_of(fill.colour))};
            static_cast<void>(blit::store(frame.target, clip, std::span<const blit::StoreRow>(&row, 1U)));
            continue;
        }
        const blit::ColourRow row{centre_pixels(fill.rect), straight_of(fill.colour)};
        static_cast<void>(blit::blend_colour(frame.target, clip, std::span<const blit::ColourRow>(&row, 1U)));
    }
}

// The scratch's coverage blended in `colour`.
void blend_scratch(BlitterFrame& frame, const SkColor colour) {
    blit::CoverageRow row{};
    const kernels::CoverageView view = frame.scratch.view();
    row.coverage = kernels::coverage_source(view);
    row.colour = straight_of(colour);
    row.full = view.full;
    row.extents = view.extents;
    static_cast<void>(blit::blend_coverage(frame.target, whole_clip(frame.target),
                                           std::span<const blit::CoverageRow>(&row, 1U)));
}

// A shape's pixels within the target, grown by one for its antialiased edge.
SkIRect shape_area(const BlitterFrame& frame, const SkRect& bounds) {
    SkIRect area = bounds.roundOut();
    area.outset(1, 1);
    if (!area.intersect(SkIRect::MakeWH(static_cast<std::int32_t>(frame.target.width),
                                        static_cast<std::int32_t>(frame.target.height)))) {
        return SkIRect::MakeEmpty();
    }
    return area;
}

void legacy_opaque_fills(BlitterFrame& frame) {
    legacy_grid(frame, frame.opaque);
}

void kernel_opaque_fills(BlitterFrame& frame) {
    kernel_grid(frame, frame.opaque);
}

void legacy_translucent_fills(BlitterFrame& frame) {
    (*frame.canvas).clear(0xFF2B3036U);
    legacy_grid(frame, frame.translucent);
}

void kernel_translucent_fills(BlitterFrame& frame) {
    kernel_clear(frame, 0xFF2B3036U);
    kernel_grid(frame, frame.translucent);
}

void legacy_rounded(BlitterFrame& frame, const std::array<RoundedFill, rounded_fill_count>& fills) {
    (*frame.canvas).clear(0xFFF0F0F0U);
    SkPaint paint;
    paint.setAntiAlias(true);
    for (const RoundedFill& fill : fills) {
        paint.setColor(fill.colour);
        (*frame.canvas).drawRRect(fill.shape, paint);
    }
}

// A rounded rectangle's coverage over `area` made and blended.
void kernel_rounded_area(BlitterFrame& frame, const RoundedFill& fill, const SkIRect& area) {
    if (area.isEmpty()) return;
    frame.scratch.reserve(static_cast<std::size_t>(area.width()) * static_cast<std::size_t>(area.height()), 0U);
    const kernels::GeneratorStatus status =
        kernels::rrect_coverage(kernels::identity_map(), fill.shape, kernels::Edges::antialiased, area, frame.scratch,
                                kernels::CoverageUse::blend);
    if (status == kernels::GeneratorStatus::written) blend_scratch(frame, fill.colour);
}

// As GUI.Forms' frame kernel draws one: the rows clear of the corners
// (rrect_whole_rows) as one colour, coverage only above and below them.
void kernel_rounded(BlitterFrame& frame, const std::array<RoundedFill, rounded_fill_count>& fills) {
    kernel_clear(frame, 0xFFF0F0F0U);
    for (const RoundedFill& fill : fills) {
        const SkIRect area = shape_area(frame, fill.shape.rect());
        if (area.isEmpty()) continue;
        const std::optional<blit::PixelRect> whole = kernels::rrect_whole_rows(kernels::identity_map(), fill.shape);
        if (!whole.has_value()) {
            kernel_rounded_area(frame, fill, area);
            continue;
        }
        const blit::ColourRow row{*whole, straight_of(fill.colour)};
        static_cast<void>(blit::blend_colour(frame.target, whole_clip(frame.target),
                                             std::span<const blit::ColourRow>(&row, 1U)));
        const std::int32_t straight_top = static_cast<std::int32_t>((*whole).top);
        const std::int32_t straight_bottom = static_cast<std::int32_t>((*whole).bottom);
        kernel_rounded_area(frame, fill,
                            SkIRect::MakeLTRB(area.left(), area.top(), area.right(), std::min(area.bottom(), straight_top)));
        kernel_rounded_area(frame, fill, SkIRect::MakeLTRB(area.left(), std::max(area.top(), straight_bottom),
                                                           area.right(), area.bottom()));
    }
}

// The rounded rectangles' two kernel stages apart: their coverage made and
// not blended, and coverage made once (the last shape's) blended at every
// shape's place.
void kernel_rounded_coverage_only(BlitterFrame& frame) {
    kernel_clear(frame, 0xFFF0F0F0U);
    for (const RoundedFill& fill : frame.rounded) {
        const SkIRect area = shape_area(frame, fill.shape.rect());
        if (area.isEmpty()) continue;
        frame.scratch.reserve(static_cast<std::size_t>(area.width()) * static_cast<std::size_t>(area.height()), 0U);
        static_cast<void>(kernels::rrect_coverage(kernels::identity_map(), fill.shape, kernels::Edges::antialiased,
                                                  area, frame.scratch, kernels::CoverageUse::blend));
    }
}

void kernel_rounded_blend_only(BlitterFrame& frame) {
    kernel_clear(frame, 0xFFF0F0F0U);
    for (const RoundedFill& fill : frame.rounded) {
        const SkIRect area = shape_area(frame, fill.shape.rect());
        if (area.isEmpty()) continue;
        blit::CoverageRow row{};
        row.coverage = kernels::coverage_source(frame.scratch.view());
        row.coverage.left = area.left();
        row.coverage.top = area.top();
        row.colour = straight_of(fill.colour);
        static_cast<void>(blit::blend_coverage(frame.target, whole_clip(frame.target),
                                               std::span<const blit::CoverageRow>(&row, 1U)));
    }
}

void legacy_rounded_rects(BlitterFrame& frame) {
    legacy_rounded(frame, frame.rounded);
}

void kernel_rounded_rects(BlitterFrame& frame) {
    kernel_rounded(frame, frame.rounded);
}

void legacy_unsnapped_rounded_rects(BlitterFrame& frame) {
    legacy_rounded(frame, frame.unsnapped);
}

void kernel_unsnapped_rounded_rects(BlitterFrame& frame) {
    kernel_rounded(frame, frame.unsnapped);
}

void legacy_paths(BlitterFrame& frame) {
    (*frame.canvas).clear(0xFFF0F0F0U);
    SkPaint paint;
    paint.setAntiAlias(true);
    for (const PathFill& fill : frame.paths) {
        paint.setColor(fill.colour);
        (*frame.canvas).drawPath(fill.path, paint);
    }
}

void kernel_paths(BlitterFrame& frame) {
    kernel_clear(frame, 0xFFF0F0F0U);
    for (const PathFill& fill : frame.paths) {
        const SkIRect area = shape_area(frame, fill.path.getBounds());
        if (area.isEmpty()) continue;
        frame.scratch.reserve(static_cast<std::size_t>(area.width()) * static_cast<std::size_t>(area.height()),
                              static_cast<std::size_t>(fill.path.countPoints()));
        const kernels::MappedPath device = kernels::device_path(kernels::identity_map(), fill.path, frame.scratch);
        if (device.status != kernels::GeneratorStatus::written) continue;
        const kernels::GeneratorStatus status =
            kernels::path_coverage(device.path, kernels::Edges::antialiased, area, frame.scratch,
                                   kernels::CoverageUse::blend);
        if (status == kernels::GeneratorStatus::written) blend_scratch(frame, fill.colour);
    }
}

using BlitterDraw = void (*)(BlitterFrame&);

struct BlitterCase {
    const char* name;
    BlitterDraw legacy;
    BlitterDraw kernel;
};

constexpr std::array<BlitterCase, 7> blitter_cases = {{
    {"opaque_fills", legacy_opaque_fills, kernel_opaque_fills},
    {"translucent_fills", legacy_translucent_fills, kernel_translucent_fills},
    {"rounded_rects", legacy_rounded_rects, kernel_rounded_rects},
    {"unsnapped_rounded_rects", legacy_unsnapped_rounded_rects, kernel_unsnapped_rounded_rects},
    {"rounded_rects_coverage_only", legacy_rounded_rects, kernel_rounded_coverage_only},
    {"rounded_rects_blend_only", legacy_rounded_rects, kernel_rounded_blend_only},
    {"paths", legacy_paths, kernel_paths},
}};

// One frame of `draw`, in nanoseconds.
double frame_ns(BlitterFrame& frame, const BlitterDraw draw) {
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    draw(frame);
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
    const double nanoseconds = std::chrono::duration<double, std::nano>(end - start).count();
    return nanoseconds;
}

double median_of(std::vector<double>& values) {
    const std::size_t middle = values.size() / 2U;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(middle), values.end());
    return values[middle];
}

// A case's two routes timed in alternation, a legacy frame then a kernel
// frame, after warm-up, for at least 31 pairs and 0.4 s: the medians of
// each route's frames and of each pair's ratio (kernels over legacy), so a
// load that drifts during the run weighs on both routes alike.
struct BlitterTiming {
    double legacy_ns{};
    double kernel_ns{};
    double ratio{};
    std::size_t pairs{};
};

BlitterTiming time_case(BlitterFrame& frame, const BlitterCase& entry) {
    constexpr int warm_up_frames = 2;
    constexpr std::size_t minimum_pairs = 31;
    constexpr double minimum_ns = 0.4e9;
    for (int i = 0; i < warm_up_frames; ++i) {
        entry.legacy(frame);
        entry.kernel(frame);
    }
    std::vector<double> legacy;
    std::vector<double> kernel;
    std::vector<double> ratios;
    double total = 0;
    while (ratios.size() < minimum_pairs || total < minimum_ns) {
        const double legacy_ns = frame_ns(frame, entry.legacy);
        const double kernel_ns = frame_ns(frame, entry.kernel);
        legacy.push_back(legacy_ns);
        kernel.push_back(kernel_ns);
        ratios.push_back(kernel_ns / legacy_ns);
        total += legacy_ns + kernel_ns;
    }
    BlitterTiming timing{};
    timing.pairs = ratios.size();
    timing.legacy_ns = median_of(legacy);
    timing.kernel_ns = median_of(kernel);
    timing.ratio = median_of(ratios);
    return timing;
}

int blitters() {
    constexpr int width = 1280;
    constexpr int height = 800;
    const Frame size{static_cast<float>(width), static_cast<float>(height)};
    Target target;
    if (!prepare(target, width, height)) return 3;
    BlitterFrame frame{};
    frame.canvas = (*target.surface).getCanvas();
    frame.target = blit::BlitTarget{target.pixels.data(), target.stride, static_cast<std::uint32_t>(width),
                                    static_cast<std::uint32_t>(height), false};
    grid_fills(size, 0xFF, frame.opaque);
    grid_fills(size, 0x80, frame.translucent);
    rounded_fills(size, true, frame.rounded);
    rounded_fills(size, false, frame.unsnapped);
    path_fills(size, frame.paths);
    // Skia's own choice: the legacy N32 blitters wherever they take the draw.
    gSkForceRasterPipelineBlitter = false;
    gForceHighPrecisionRasterPipeline = false;
    std::printf("case,legacy_median_ns,kernels_median_ns,median_pair_ratio,pairs\n");
    for (const BlitterCase& entry : blitter_cases) {
        const BlitterTiming timing = time_case(frame, entry);
        std::printf("%s,%.0f,%.0f,%.3f,%zu\n", entry.name, timing.legacy_ns, timing.kernel_ns, timing.ratio,
                    timing.pairs);
    }
    if ((*frame.canvas).getSaveCount() != 1 || !padding_intact(target)) return 4;
    return 0;
}

// One recorded case: its name, size, where its rows start in the file's bytes, and its pixel
// count, validated against the bytes that follow (compare reads exactly pixel_count * 4 bytes).
struct RecordedCase {
    std::string name;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::size_t pixels_offset = 0;
    std::size_t pixel_count = 0;
};

// Lists the cases of a recording already held in `bytes`. Returns false, with `recorded` partly
// filled, if a header is cut short or a case's pixels run past the end. The dimensions are
// bounded by division before any product is formed, so no size computation can wrap.
bool parse_recording(const std::vector<std::uint8_t>& bytes, std::vector<RecordedCase>& recorded) {
    constexpr std::size_t header_bytes = name_bytes + 2U * sizeof(std::uint32_t);
    constexpr std::size_t channel_bytes = 4U;
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        if (bytes.size() - offset < header_bytes) return false;
        RecordedCase entry;
        const char* const name = reinterpret_cast<const char*>(bytes.data() + offset);
        const char* const name_end = static_cast<const char*>(std::memchr(name, 0, name_bytes));
        const std::size_t name_length = name_end == nullptr ? name_bytes : static_cast<std::size_t>(name_end - name);
        entry.name.assign(name, name_length);
        std::memcpy(&entry.width, bytes.data() + offset + name_bytes, sizeof(std::uint32_t));
        std::memcpy(&entry.height, bytes.data() + offset + name_bytes + sizeof(std::uint32_t),
            sizeof(std::uint32_t));
        entry.pixels_offset = offset + header_bytes;
        const std::size_t available_pixels = (bytes.size() - entry.pixels_offset) / channel_bytes;
        if (entry.height != 0 && entry.width > available_pixels / entry.height) return false;
        // width * height <= available_pixels now, so neither product below can wrap.
        entry.pixel_count = static_cast<std::size_t>(entry.width) * entry.height;
        offset = entry.pixels_offset + entry.pixel_count * channel_bytes;
        recorded.push_back(entry);
    }
    return true;
}

// Reads a whole recording into `bytes` and lists its cases in `recorded`. Returns false, with
// `recorded` partly filled, if the file cannot be read or a case runs past its end.
bool read_recording(const char* path, std::vector<std::uint8_t>& bytes, std::vector<RecordedCase>& recorded) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    return parse_recording(bytes, recorded);
}

// Appends one case header for the reader check: a padded name and the two dimensions.
void append_case_header(std::vector<std::uint8_t>& bytes, const char* name, std::uint32_t width,
    std::uint32_t height) {
    std::array<std::uint8_t, name_bytes> padded_name{};
    std::memcpy(padded_name.data(), name, std::min(std::strlen(name), name_bytes - 1U));
    bytes.insert(bytes.end(), padded_name.begin(), padded_name.end());
    std::array<std::uint8_t, sizeof(std::uint32_t)> field{};
    std::memcpy(field.data(), &width, sizeof(std::uint32_t));
    bytes.insert(bytes.end(), field.begin(), field.end());
    std::memcpy(field.data(), &height, sizeof(std::uint32_t));
    bytes.insert(bytes.end(), field.begin(), field.end());
}

// The reader's refusals (B-stx-skia-tests-01-F1): dimensions whose byte count wraps 64 bits,
// and a case one byte short, are refused; a well-formed two-case recording is accepted with
// the validated pixel counts. Returns 0 when all hold, 7 otherwise.
int check_reader() {
    int result = 0;
    std::vector<std::uint8_t> bytes;
    std::vector<RecordedCase> recorded;
    // 0x80000000 squared times four is 2^64: a product formed before the bound would be 0.
    append_case_header(bytes, "wrap", 0x80000000U, 0x80000000U);
    if (parse_recording(bytes, recorded)) result = 7;
    bytes.clear();
    recorded.clear();
    append_case_header(bytes, "short", 2U, 1U);
    bytes.resize(bytes.size() + 7U, 0x11U);
    if (parse_recording(bytes, recorded)) result = 7;
    bytes.clear();
    recorded.clear();
    append_case_header(bytes, "pair", 2U, 1U);
    bytes.resize(bytes.size() + 8U, 0x22U);
    append_case_header(bytes, "empty", 0x80000000U, 0U);
    const bool accepted = parse_recording(bytes, recorded);
    if (!accepted || recorded.size() != 2U || recorded[0].pixel_count != 2U || recorded[1].pixel_count != 0U) {
        result = 7;
    }
    std::printf("reader check %s\n", result == 0 ? "ok" : "FAILED");
    return result;
}

// This program's architecture, as a bound's arch= names it.
#if defined(__x86_64__) || defined(_M_X64)
constexpr const char* bound_architecture = "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
constexpr const char* bound_architecture = "arm64";
#elif defined(__wasm__)
constexpr const char* bound_architecture = "wasm";
#else
constexpr const char* bound_architecture = "other";
#endif

// The bound for one label and case: the largest channel difference, and the most pixels that
// may differ (-1 for any number).
struct TierBound {
    std::string label;
    std::string name;
    int largest = 0;
    long pixels = -1;
};

// Reads '<label> <case> <largest> [pixels=<n>] [arch=<x86_64|arm64|wasm>] <reason...>' lines;
// '#' starts a comment line. A bound with arch= holds only on that architecture and is left out
// elsewhere.
bool read_bounds(const char* path, std::vector<TierBound>& bounds) {
    std::ifstream input(path);
    if (!input) return false;
    std::string line;
    while (std::getline(input, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream fields(line);
        TierBound bound;
        std::string option;
        std::string architecture;
        if (!(fields >> bound.label >> bound.name >> bound.largest)) return false;
        if ((fields >> option) && option.rfind("pixels=", 0) == 0) {
            bound.pixels = std::stol(option.substr(7));
            if (!(fields >> option)) option.clear();
        }
        if (option.rfind("arch=", 0) == 0) architecture = option.substr(5);
        if (!architecture.empty() && architecture != bound_architecture) continue;
        bounds.push_back(bound);
    }
    return true;
}

// Returns a pointer into `bounds`, so a temporary list is refused.
const TierBound* find_bound(std::vector<TierBound>&& bounds, const std::string& label, const std::string& name) = delete;
const TierBound* find_bound(const std::vector<TierBound>& bounds, const std::string& label, const std::string& name) {
    for (const TierBound& bound : bounds) {
        if (bound.label == label && bound.name == name) return &bound;
    }
    return nullptr;
}

int compare(const char* bounds_path, const char* label_text, const char* first_path, const char* second_path) {
    std::vector<TierBound> bounds;
    std::vector<std::uint8_t> first_bytes;
    std::vector<std::uint8_t> second_bytes;
    std::vector<RecordedCase> first;
    std::vector<RecordedCase> second;
    if (!read_bounds(bounds_path, bounds)) return 2;
    if (!read_recording(first_path, first_bytes, first) || !read_recording(second_path, second_bytes, second)) return 2;
    if (first.size() != second.size()) return 2;
    const std::string label(label_text);
    int result = 0;
    for (std::size_t index = 0; index < first.size(); ++index) {
        const RecordedCase& a = first[index];
        const RecordedCase& b = second[index];
        if (a.name != b.name || a.width != b.width || a.height != b.height) return 2;
        // Both cases have the same dimensions, and each count was validated against its own file.
        const std::size_t pixel_count = a.pixel_count;
        long differing = 0;
        int largest = 0;
        for (std::size_t pixel = 0; pixel < pixel_count; ++pixel) {
            int pixel_largest = 0;
            for (std::size_t channel = 0; channel < 4U; ++channel) {
                const int x = first_bytes[a.pixels_offset + pixel * 4U + channel];
                const int y = second_bytes[b.pixels_offset + pixel * 4U + channel];
                const int difference = x > y ? x - y : y - x;
                pixel_largest = std::max(pixel_largest, difference);
            }
            if (pixel_largest != 0) ++differing;
            largest = std::max(largest, pixel_largest);
        }
        const TierBound* const bound = find_bound(bounds, label, a.name);
        const char* verdict = "ok";
        if (differing != 0 && bound == nullptr) {
            verdict = "UNLISTED";
        } else if (bound != nullptr &&
                   (largest > (*bound).largest || ((*bound).pixels >= 0 && differing > (*bound).pixels))) {
            verdict = "EXCEEDS";
        }
        if (std::strcmp(verdict, "ok") != 0) result = 1;
        std::printf("%s %s pixels=%ld/%zu largest=%d %s\n", label.c_str(), a.name.c_str(), differing,
            pixel_count, largest, verdict);
    }
    return result;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--check-reader") == 0) return check_reader();
    Inputs inputs;
    inputs.opaque_image = make_image(0xFF);
    inputs.translucent_image = make_image(0x9C);
    inputs.glyphs = make_glyphs();
    if (!inputs.opaque_image || !inputs.translucent_image || !inputs.glyphs) return 6;
    if (argc == 6 && std::strcmp(argv[1], "--compare") == 0) return compare(argv[2], argv[3], argv[4], argv[5]);
    int first_argument = 1;
    const bool portable = argc >= 2 && std::strcmp(argv[1], "--dispatch-autovectorized") == 0;
    const bool intrinsic = argc >= 2 && std::strcmp(argv[1], "--dispatch-intrinsics") == 0;
    if (portable && !stx_skia::simd::request_path(stx_skia::simd::Path::autovectorized)) return 7;
    if (intrinsic && !stx_skia::simd::request_path(stx_skia::simd::Path::intrinsics)) return 7;
    if (portable || intrinsic || (argc >= 2 && std::strcmp(argv[1], "--dispatch") == 0)) {
        SkGraphics::Init();
        std::fprintf(stderr, "level=%s\n", stx_skia::simd::level_name(stx_skia::simd::selected_level()));
        std::fprintf(stderr, "path=%s\n", stx_skia::simd::path_name(stx_skia::simd::selected_path()));
        std::fprintf(stderr, "raster_highp=%zu raster_lowp=%zu\n",
                     SkOpts::raster_pipeline_highp_stride, SkOpts::raster_pipeline_lowp_stride);
        first_argument = 2;
    }
    const int remaining = argc - first_argument;
    if (remaining == 1 && std::strcmp(argv[first_argument], "--benchmark") == 0) return benchmark(inputs);
    if (remaining == 1 && std::strcmp(argv[first_argument], "--blitters") == 0) return blitters();
    if (remaining == 2) return record(argv[first_argument], argv[first_argument + 1], nullptr, inputs);
    if (remaining == 3) {
        return record(argv[first_argument], argv[first_argument + 1], argv[first_argument + 2], inputs);
    }
    std::fprintf(stderr, "usage: stx_skia_isa_workload_tests [--dispatch] <default.raw> <highp.raw> [<legacy.raw>] | "
        "[--dispatch] --benchmark | [--dispatch] --blitters | --compare <bounds> <label> <a.raw> <b.raw> | --check-reader\n");
    return 2;
}
