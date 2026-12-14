// Stage 3: partly filled buffers.
#include <array>
#include <optional>

namespace fixture {

int filled_on_one_path(const bool full, const int seed) {
    int digits[4] = {};
    digits[0] = seed;
    if (full) {
        digits[3] = seed + 1;
    }
    return digits[0] + digits[3]; // expect: cond-init-buffer
}

int filled_on_one_path_guarded(const bool full, const int seed) {
    int digits[4] = {};
    digits[0] = seed;
    if (full) {
        digits[3] = seed + 1;
    }
    if (full) {
        return digits[0] + digits[3];
    }
    return digits[0];
}

int filled_by_loop(const int seed) {
    int squares[8];
    for (int index = 0; index < 8; ++index) {
        squares[index] = seed * index;
    }
    return squares[5];
}

int read_beyond_filled(const int position, const int seed) {
    int table[4];
    table[0] = seed;
    table[1] = seed + 1;
    return table[position]; // expect: cond-init-buffer
}

int standard_array_filled(const int seed) {
    std::array<int, 3> lanes;
    lanes.fill(seed);
    return lanes[2];
}

int standard_array_partly(const int seed) {
    std::array<int, 3> lanes;
    lanes[0] = seed;
    return lanes[1]; // expect: cond-init-buffer
}

int carried_elements(const bool full, const int seed) {
    std::array<std::optional<int>, 2> cells;
    cells[0] = seed;
    if (full) {
        cells[1] = seed + 1;
    }
    const int result = cells[1].value_or(-1);
    return result;
}

} // namespace fixture
