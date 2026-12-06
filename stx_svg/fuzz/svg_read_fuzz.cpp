// The reader under tight limits: any input either refuses by name or gives
// a drawing that Drawing::open accepts (the counting and writing walks
// agreed, every index in range). With STX_SVG_FUZZ_STANDALONE it runs a few
// fixed inputs as a test.

#include "stx_svg/reader.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    stx_svg::Limits limits = stx_svg::icon_limits();
    limits.input_bytes = 65536U;
    limits.draws = 256U;
    limits.verbs = 4096U;
    limits.points = 12288U;
    limits.visits = 2048U;
    const std::span<const char> text(reinterpret_cast<const char*>(data), size);
    const stx_svg::OwnedDrawing owned = stx_svg::read_drawing(text, limits);
    if (owned.succeeded() && !owned.drawing().valid()) std::abort();
    if (owned.failure().error == stx_svg::ReadError::internal) std::abort();
    return 0;
}

#if defined(STX_SVG_FUZZ_STANDALONE)
int main() {
    const char* const inputs[] = {
        "",
        "<svg/>",
        "<svg xmlns='http://www.w3.org/2000/svg'><path d='M0 0 A 1 1 0 1 1 5 5 Z'/></svg>",
        "<svg><g id='a'><use href='#a'/></g></svg>",
        "<svg><linearGradient id='g' href='#g'/><rect width='1' height='1' fill='url(#g)'/></svg>",
        "<svg><clipPath id='c' clip-path='url(#c)'><rect/></clipPath><rect clip-path='url(#c)'/></svg>",
        "<svg><style>@media x{a{}} .a,.b{fill:red;</style><rect class='a' width='1' height='1'/></svg>",
    };
    for (const char* const input : inputs) {
        (void)LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(input), std::strlen(input));
    }
    return 0;
}
#endif
