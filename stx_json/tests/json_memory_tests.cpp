// Bounded memory: read() allocates no more than read_bytes_bound() says
// for any input of that size, valid or hostile. This program replaces the
// global operator new and delete with ones that count the bytes alive and
// end the process with "allocation cap" when an allocation would pass the
// cap of the moment.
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
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <vector>

namespace {

// Bytes alive through the replaced operators, and the cap (0: none). Each
// allocation carries its size in a 16-byte header so delete can count it.
std::size_t live_bytes = 0U;
std::size_t cap_bytes = 0U;
constexpr std::size_t header_bytes = 16U;

void* counted_allocate(const std::size_t bytes) noexcept {
    if (cap_bytes != 0U && (bytes > cap_bytes || live_bytes > cap_bytes - bytes)) {
        std::fputs("allocation cap passed\n", stderr);
        std::abort();
    }
    void* const block = std::malloc(bytes + header_bytes);
    if (block == nullptr) return nullptr;
    std::memcpy(block, &bytes, sizeof(bytes));
    live_bytes += bytes;
    return static_cast<char*>(block) + header_bytes;
}

void counted_release(void* const pointer) noexcept {
    if (pointer == nullptr) return;
    char* const block = static_cast<char*>(pointer) - header_bytes;
    std::size_t bytes = 0U;
    std::memcpy(&bytes, block, sizeof(bytes));
    live_bytes -= bytes;
    std::free(block);
}

} // namespace

void* operator new(const std::size_t bytes) {
    void* const pointer = counted_allocate(bytes);
    if (pointer == nullptr) throw std::bad_alloc();
    return pointer;
}

void* operator new[](const std::size_t bytes) {
    void* const pointer = counted_allocate(bytes);
    if (pointer == nullptr) throw std::bad_alloc();
    return pointer;
}

void* operator new(const std::size_t bytes, const std::nothrow_t&) noexcept { return counted_allocate(bytes); }

void* operator new[](const std::size_t bytes, const std::nothrow_t&) noexcept { return counted_allocate(bytes); }

void operator delete(void* const pointer) noexcept { counted_release(pointer); }

void operator delete[](void* const pointer) noexcept { counted_release(pointer); }

void operator delete(void* const pointer, std::size_t) noexcept { counted_release(pointer); }

void operator delete[](void* const pointer, std::size_t) noexcept { counted_release(pointer); }

void operator delete(void* const pointer, const std::nothrow_t&) noexcept { counted_release(pointer); }

void operator delete[](void* const pointer, const std::nothrow_t&) noexcept { counted_release(pointer); }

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
            // The input itself is allocated before the cap is set; the cap
            // is what read() may add.
            cap_bytes = live_bytes + bound;
            {
                const stx_json::ReadResult result = stx_json::read(input, limits);
                static_cast<void>(result);
            }
            cap_bytes = 0U;
        }
    }
    std::printf("every hostile input read within read_bytes_bound (largest %zu bytes)\n", largest_bound);
    return 0;
}

int run_below() {
    std::string zeros = "[0";
    while (zeros.size() < 4096U) zeros += ",0";
    zeros += "]";
    // What this input's read takes: its arena and node block, found with a
    // Reader over blocks this program owns (allocated before the cap).
    stx_json::Reader reader{};
    std::vector<char> arena(stx_json::Reader::arena_bytes(zeros));
    const stx_json::ReadFailure prepared = reader.prepare(zeros, stx_json::Limits{}, stx_json::Options{}, arena);
    if (prepared.error != stx_json::Error::none) return 3;
    const std::size_t needed = zeros.size() + reader.node_block_bytes();
    cap_bytes = live_bytes + needed - 1U;
    const stx_json::ReadResult result = stx_json::read(zeros);
    cap_bytes = 0U;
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
    const stx_json::ReadResult warm = stx_json::read("[0]");
    static_cast<void>(warm);
    const std::string_view mode = argv[1];
    if (mode == "within") return run_within();
    if (mode == "below") return run_below();
    std::fputs("unknown mode\n", stderr);
    return 2;
}
