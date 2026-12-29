// Bounded memory: read() takes no more than read_bytes_bound() says for
// any input of that size, valid or hostile. The reads take their blocks
// from a counting BlockSource (json.hpp), which holds the bytes alive and
// ends the process with "allocation cap" when a block would pass the cap
// of the moment. No global operator is replaced, so the program links and
// runs under every sanitizer (a replaced operator new collides with
// TSan's, which libclang_rt.tsan_cxx defines strongly).
//
//   stx_json_memory_tests within   reads every hostile input under the cap
//                                  read_bytes_bound() states for it; exits 0
//                                  when none passed it.
//   stx_json_memory_tests below    reads one input with the cap one byte
//                                  under what it needs; must die (ctest runs
//                                  it through tests/death_check.cmake), which
//                                  shows the cap is live.

#include "stx_json/json.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace {

// Bytes alive in blocks this source gave, and the cap (0: none).
class CountingSource final : public stx_json::BlockSource {
public:
    [[nodiscard]] void* take(const std::size_t bytes) noexcept override {
        if (cap_bytes != 0U && (bytes > cap_bytes || live_bytes > cap_bytes - bytes)) {
            std::fputs("allocation cap passed\n", stderr);
            std::abort();
        }
        void* const block = ::operator new(bytes, alignment, std::nothrow);
        if (block == nullptr) return nullptr;
        live_bytes += bytes;
        taken += 1U;
        return block;
    }

    void give(void* const block, const std::size_t bytes) noexcept override {
        live_bytes -= bytes;
        given += 1U;
        ::operator delete(block, alignment);
    }

    std::size_t live_bytes = 0U;
    std::size_t cap_bytes = 0U;
    std::size_t taken = 0U;
    std::size_t given = 0U;

private:
    static constexpr std::align_val_t alignment{stx_json::block_alignment};
};

CountingSource counted{};

} // namespace

namespace {

// Hostile shapes, each about `size` bytes: what a reader that sized its
// storage by the input's shape, or grew it per value, would pay most for.
std::vector<std::string> hostile_inputs(const std::size_t size) {
    std::vector<std::string> inputs{};
    inputs.push_back(std::string(size, ','));
    inputs.push_back(std::string(size, '['));
    inputs.push_back(std::string(size, ':'));
    std::string zeros = "[0";
    while (zeros.size() + 2U < size) zeros += ",0";
    inputs.push_back(zeros + "]");
    std::string empties = "[[]";
    while (empties.size() + 3U < size) empties += ",[]";
    inputs.push_back(empties + "]");
    std::string members = "{\"\":0";
    std::size_t index = 0U;
    while (members.size() + 16U < size) {
        members += ",\"" + std::to_string(index) + "\":0";
        index += 1U;
    }
    inputs.push_back(members + "}");
    inputs.push_back(members + ",\"0\":0}");
    std::string escapes = "\"";
    while (escapes.size() + 6U < size) escapes += "\\u00e9";
    inputs.push_back(escapes + "\"");
    inputs.push_back("[\"" + std::string(size - 4U, ',') + "\"]");
    std::string nested{};
    while (nested.size() + 2U < size / 2U) nested += "[{\"a\":";
    inputs.push_back(nested);
    return inputs;
}

int run_within() {
    const stx_json::Limits limits{};
    std::size_t largest_bound = 0U;
    for (const std::size_t size : {std::size_t{1}, std::size_t{64}, std::size_t{4096}, std::size_t{262144}}) {
        for (const std::string& input : hostile_inputs(size < 32U ? 32U : size)) {
            const std::size_t bound = stx_json::read_bytes_bound(input.size(), limits);
            if (bound > largest_bound) largest_bound = bound;
            // The cap is what read() may add to what is alive.
            counted.cap_bytes = counted.live_bytes + bound;
            {
                const stx_json::ReadResult result = stx_json::read(input, counted, limits);
                static_cast<void>(result);
            }
            counted.cap_bytes = 0U;
        }
    }
    // The count is live: every read took its blocks here, and gave them all back.
    if (counted.taken == 0U || counted.taken != counted.given || counted.live_bytes != 0U) {
        std::fprintf(stderr, "blocks taken %zu, given back %zu, alive %zu bytes\n", counted.taken, counted.given,
                     counted.live_bytes);
        return 1;
    }
    std::printf("every hostile input read within read_bytes_bound (largest %zu bytes)\n", largest_bound);
    return 0;
}

int run_below() {
    std::string zeros = "[0";
    while (zeros.size() < 4096U) zeros += ",0";
    zeros += "]";
    // What this input's read takes: its arena and node block, found with a
    // Reader over blocks this program owns.
    stx_json::Reader reader{};
    std::vector<char> arena(stx_json::Reader::arena_bytes(zeros));
    const stx_json::ReadFailure prepared = reader.prepare(zeros, stx_json::Limits{}, stx_json::Options{}, arena);
    if (prepared.error != stx_json::Error::none) return 3;
    const std::size_t needed = zeros.size() + reader.node_block_bytes();
    counted.cap_bytes = counted.live_bytes + needed - 1U;
    const stx_json::ReadResult result = stx_json::read(zeros, counted);
    counted.cap_bytes = 0U;
    std::printf("survived: the read fitted under a cap one byte too small (%d)\n", result.succeeded() ? 1 : 0);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fputs("usage: stx_json_memory_tests within|below\n", stderr);
        return 2;
    }
    // One read before any cap, so whatever the first read sets up once
    // (STXlib's SIMD level is chosen at its first query) is not counted.
    {
        const stx_json::ReadResult warm = stx_json::read("[0]", counted);
        static_cast<void>(warm);
    }
    const std::string_view mode = argv[1];
    if (mode == "within") return run_within();
    if (mode == "below") return run_below();
    std::fputs("unknown mode\n", stderr);
    return 2;
}
