// A consumer of an installed stx_conv: a surface through a small lattice
// passes through its nodes.
#include <stx_conv/surface.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

int main() {
    stx_conv::surface::SurfaceShape shape;
    shape.nodes_u = 5U;
    shape.nodes_v = 4U;
    stx_conv::surface::Surface surface(shape);
    std::vector<double> nodes(shape.nodes_u * shape.nodes_v, 0.0);
    for (std::size_t index = 0U; index < nodes.size(); ++index) nodes[index] = static_cast<double>(index % 7U);
    if (surface.compile(nodes, {}, {}) != stx_conv::Status::ok) return 1;
    std::array<double, 1> value{};
    if (surface.evaluate(2.0, 1.0, value) != stx_conv::Status::ok) return 2;
    if (std::fabs(value[0] - nodes[1U * shape.nodes_u + 2U]) > 1e-12) return 3;
    return 0;
}
