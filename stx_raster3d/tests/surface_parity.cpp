// stxlib::conv::Surface against stx_conv's surface, bit for bit (STXC J9). GUI.Forms' 3D plots
// moved from stx_conv's surface to STXlib's restatement of it; their pictures stay the same
// bytes only if every value and derivative does. Every closure, bubble, periodic u, seam table
// and channel count, on lattices from two nodes up, with smooth, random and stepped data, at
// nodes, cell edges, interior points, clamped and wrapped coordinates. Values are compared as
// bits, so a signed zero or a NaN pattern that differs is a failure. The tessellation and
// picking then run on the STXlib surface (stx_raster3d_tests); this file proves the surface
// under them unchanged.

#include <stxlib/conv.hpp>

#include <stx_conv/surface.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace {

namespace old_surface = stx_conv::surface;
namespace conv = stxlib::conv;

std::size_t checks = 0U;

void require(bool condition, const char* message) {
    ++checks;
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
}

bool same_bits(double a, double b) {
    std::uint64_t x = 0U;
    std::uint64_t y = 0U;
    std::memcpy(&x, &a, sizeof x);
    std::memcpy(&y, &b, sizeof y);
    return x == y;
}

// A fixed sequence in [0, 1).
struct Sequence final {
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    double next() {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        const std::uint64_t high = state >> 11U;
        const double value = static_cast<double>(high) / 9007199254740992.0;
        return value;
    }
};

enum class Data : std::uint8_t { smooth, random, stepped };

std::vector<double> lattice(std::size_t nu, std::size_t nv, std::size_t channels, Data data, Sequence& sequence) {
    std::vector<double> nodes(nu * nv * channels, 0.0);
    for (std::size_t v = 0U; v < nv; ++v) {
        double level = 0.0;
        for (std::size_t u = 0U; u < nu; ++u) {
            const double draw = sequence.next();
            level = level + (draw < 0.4 ? 0.0 : draw < 0.8 ? sequence.next() : 5.0 * sequence.next());
            for (std::size_t channel = 0U; channel < channels; ++channel) {
                const double x = static_cast<double>(u);
                const double y = static_cast<double>(v);
                double value = 0.0;
                if (data == Data::smooth) {
                    value = std::sin(0.7 * x + static_cast<double>(channel)) * std::cos(0.45 * y) + 0.05 * x * y;
                } else if (data == Data::random) {
                    value = sequence.next() * 4.0 - 2.0;
                } else {
                    value = channel == 0U ? level : level * static_cast<double>(channel + 1U) - y;
                }
                nodes[(v * nu + u) * channels + channel] = value;
            }
        }
    }
    return nodes;
}

std::vector<std::uint8_t> seams_of(std::size_t nodes, std::size_t pattern) {
    std::vector<std::uint8_t> seams;
    if (pattern == 0U || nodes < 4U) return seams;
    seams.assign(nodes, 0U);
    seams[nodes / 2U] = 1U;
    if (pattern == 2U && nodes >= 6U) seams[1] = 1U;
    return seams;
}

void compare_at(const old_surface::Surface& before, const conv::Surface& after, std::size_t channels, double u,
                double v) {
    std::array<double, 4> old_values{};
    double new_values[4]{};
    const bool old_ok = before.evaluate(u, v, old_values) == stx_conv::Status::ok;
    const bool new_ok = after.evaluate(u, v, stxlib::MutableView<double>(new_values, 4U)).succeeded();
    require(old_ok == new_ok, "both surfaces accept or refuse the same coordinate");
    if (old_ok) {
        for (std::size_t channel = 0U; channel < channels; ++channel) {
            require(same_bits(old_values[channel], new_values[channel]), "evaluate: the same bits");
        }
    }
    old_surface::SurfaceSample old_sample;
    conv::SurfaceSample new_sample;
    const bool old_derivative_ok = before.evaluate_with_derivatives(u, v, old_sample) == stx_conv::Status::ok;
    const bool new_derivative_ok = after.evaluate_with_derivatives(u, v, new_sample).succeeded();
    require(old_derivative_ok == new_derivative_ok, "both derivative paths accept or refuse the same coordinate");
    if (!old_derivative_ok) return;
    for (std::size_t channel = 0U; channel < channels; ++channel) {
        require(same_bits(old_sample.value[channel], new_sample.value[channel]), "derivative path: the same value bits");
        require(same_bits(old_sample.along_u[channel], new_sample.along_u[channel]), "along u: the same bits");
        require(same_bits(old_sample.along_v[channel], new_sample.along_v[channel]), "along v: the same bits");
    }
}

void compare_shape(const old_surface::SurfaceShape& shape, Data data, std::size_t seam_u, std::size_t seam_v,
                   Sequence& sequence) {
    conv::SurfaceShape new_shape;
    new_shape.nodes_u = shape.nodes_u;
    new_shape.nodes_v = shape.nodes_v;
    new_shape.channels = shape.channels;
    new_shape.periodic_u = shape.periodic_u;
    new_shape.closure = shape.closure == old_surface::Closure::paper ? conv::SurfaceClosure::paper : conv::SurfaceClosure::cubic;
    new_shape.bubble = shape.bubble == old_surface::Bubble::none       ? conv::SurfaceBubble::none
                       : shape.bubble == old_surface::Bubble::standard ? conv::SurfaceBubble::standard
                                                                       : conv::SurfaceBubble::continuous;
    old_surface::Surface before(shape);
    stxlib::OperationResult<conv::Surface> made = conv::Surface::make(new_shape);
    require(made.succeeded(), "the STXlib surface is made for every shape stx_conv takes");
    conv::Surface after = std::move(made).take_value();
    const std::vector<double> nodes = lattice(shape.nodes_u, shape.nodes_v, shape.channels, data, sequence);
    const std::vector<std::uint8_t> seams_u = seams_of(shape.nodes_u, seam_u);
    const std::vector<std::uint8_t> seams_v = seams_of(shape.nodes_v, seam_v);
    require(before.compile(nodes, seams_u, seams_v) == stx_conv::Status::ok, "stx_conv compiles the lattice");
    require(after
                .compile(stxlib::View<double>(nodes.data(), nodes.size()),
                         stxlib::View<stxlib::u8>(seams_u.data(), seams_u.size()),
                         stxlib::View<stxlib::u8>(seams_v.data(), seams_v.size()))
                .succeeded(),
            "STXlib compiles the lattice");
    require(before.cells_u() == after.cells_u() && before.cells_v() == after.cells_v(), "the same cells");
    const double extent_u = static_cast<double>(before.cells_u());
    const double extent_v = static_cast<double>(before.cells_v());
    // Every node, every cell edge midpoint, and quarter steps across each cell.
    for (double v = -0.5; v <= extent_v + 0.5; v += 0.25) {
        for (double u = -0.5; u <= extent_u + 0.5; u += 0.25) compare_at(before, after, shape.channels, u, v);
    }
    // Random points, wrapped and clamped coordinates, signed zeros, the far wrap
    // (A-stx-codecs-01-F3) and refused coordinates.
    for (std::size_t trial = 0U; trial < 64U; ++trial) {
        const double u = (sequence.next() * 3.0 - 1.0) * extent_u;
        const double v = (sequence.next() * 1.4 - 0.2) * extent_v;
        compare_at(before, after, shape.channels, u, v);
    }
    compare_at(before, after, shape.channels, -0.0, -0.0);
    compare_at(before, after, shape.channels, extent_u, extent_v);
    compare_at(before, after, shape.channels, extent_u - 1e-9, 1e-300);
    compare_at(before, after, shape.channels, 13510798882111490.0, 0.5);
    compare_at(before, after, shape.channels, -13510798882111490.0, 0.5);
    compare_at(before, after, shape.channels, 1e300, -1e300);
    compare_at(before, after, shape.channels, std::nan(""), 0.5);
    compare_at(before, after, shape.channels, 0.5, std::numeric_limits<double>::infinity());
}

} // namespace

int main() {
    Sequence sequence;
    const std::array<std::array<std::size_t, 2>, 7> sizes{{{2U, 2U}, {3U, 2U}, {4U, 3U}, {5U, 7U}, {6U, 5U}, {9U, 6U}, {13U, 11U}}};
    const std::array<std::size_t, 3> channel_counts{1U, 3U, 4U};
    const std::array<old_surface::Closure, 2> closures{old_surface::Closure::paper, old_surface::Closure::cubic};
    const std::array<old_surface::Bubble, 3> bubbles{old_surface::Bubble::none, old_surface::Bubble::standard,
                                                     old_surface::Bubble::continuous};
    const std::array<Data, 3> data_kinds{Data::smooth, Data::random, Data::stepped};
    std::size_t shapes = 0U;
    for (const std::array<std::size_t, 2>& size : sizes) {
        for (std::size_t periodic = 0U; periodic < 2U; ++periodic) {
            if (periodic == 1U && size[0] < 3U) continue;
            for (const old_surface::Closure closure : closures) {
                for (const old_surface::Bubble bubble : bubbles) {
                    for (const std::size_t channels : channel_counts) {
                        for (const Data data : data_kinds) {
                            for (std::size_t seam = 0U; seam < 3U; ++seam) {
                                old_surface::SurfaceShape shape;
                                shape.nodes_u = size[0];
                                shape.nodes_v = size[1];
                                shape.channels = channels;
                                shape.periodic_u = periodic == 1U;
                                shape.closure = closure;
                                shape.bubble = bubble;
                                compare_shape(shape, data, seam, (seam + 1U) % 3U, sequence);
                                ++shapes;
                            }
                        }
                    }
                }
            }
        }
    }
    // GUI.Forms' Plot3DView's own shape (plot3d_scene.cpp): four channels, open u, cubic
    // closure, continuous bubble, no seams, on a larger lattice.
    old_surface::SurfaceShape plot;
    plot.nodes_u = 41U;
    plot.nodes_v = 33U;
    plot.channels = 4U;
    compare_shape(plot, Data::smooth, 0U, 0U, sequence);
    compare_shape(plot, Data::random, 0U, 0U, sequence);
    std::printf("stx_raster3d surface parity: %zu shapes, %zu checks, every value and derivative the same bits\n",
                shapes + 2U, checks);
    return 0;
}
