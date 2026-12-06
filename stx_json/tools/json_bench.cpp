// stx_json_bench: read speed on standard corpora, a tool and not a test.
//
//   stx_json_bench [--rounds N] FILE...
//
// For each file (twitter.json, citm_catalog.json and canada.json are the
// usual three; simdjson's jsonexamples/ has them) it reports the median of
// N rounds (default 51) in MB/s (10^6 bytes per second) of:
//   read            stx_json::read with the selected kernels
//   read scalar     the same with the scalar reference kernels
//   read + values   read, then every number through number() and every
//                   string's bytes touched (what a consumer that uses the
//                   whole document pays; simdjson and yyjson convert numbers
//                   while parsing, so this is the row to set beside theirs)
//   yyjson          yyjson_read (which converts every number as it parses,
//                   so compare it with "read + values"), when built with
//                   -DSTX_JSON_BENCH_YYJSON_DIR=<yyjson source checkout>
//                   (MIT; never vendored here)
// Compare simdjson with its own benchmark (simdjson's `parse` tool on the
// same files and machine): its numbers are reported the same way.

#include "stx_json/json.hpp"

#if defined(STX_JSON_BENCH_YYJSON)
#include "yyjson.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::string read_file(const char* const path) {
    std::ifstream stream(path, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    return bytes;
}

// What a walk computed, kept so the work cannot be dropped.
double sink = 0.0;

void walk_values(const stx_json::Document& document) {
    const std::span<const stx_json::detail::Node> nodes = document.nodes();
    double total = 0.0;
    for (std::size_t index = 0U; index < nodes.size(); ++index) {
        const stx_json::detail::NodeKind kind = nodes[index].kind;
        if (kind == stx_json::detail::NodeKind::number) {
            const std::optional<double> value = document.number(stx_json::ValueRef{static_cast<std::uint32_t>(index)});
            if (value.has_value()) total += *value;
        } else if (kind == stx_json::detail::NodeKind::string) {
            const std::string_view text = document.node_text(nodes[index]);
            total += text.empty() ? 0.0 : static_cast<double>(static_cast<unsigned char>(text.back()));
        }
    }
    sink += total;
}

enum class Mode : std::uint8_t {
    read = 0,
    read_scalar = 1,
    read_values = 2,
    yyjson = 3,
};

// One round's seconds.
double one_round(const std::string& bytes, const Mode mode) {
    const Clock::time_point start = Clock::now();
    if (mode == Mode::yyjson) {
#if defined(STX_JSON_BENCH_YYJSON)
        yyjson_doc* const document = yyjson_read(bytes.data(), bytes.size(), 0);
        if (document == nullptr) std::abort();
        sink += static_cast<double>(yyjson_doc_get_val_count(document));
        yyjson_doc_free(document);
#endif
    } else {
        stx_json::Options options{};
        if (mode == Mode::read_scalar) options.scan = stx_json::Scan::scalar;
        const stx_json::ReadResult result = stx_json::read(bytes, stx_json::Limits{}, options);
        if (!result.succeeded()) {
            std::fprintf(stderr, "refused: %s at byte %zu\n",
                         std::string(stx_json::error_name((*result.failure()).error)).c_str(),
                         (*result.failure()).position.byte_offset);
            std::exit(1);
        }
        if (mode == Mode::read_values) walk_values(*result.document());
        sink += static_cast<double>((*result.document()).node_count());
    }
    const Clock::time_point end = Clock::now();
    const double seconds = std::chrono::duration<double>(end - start).count();
    return seconds;
}

double median_megabytes_per_second(const std::string& bytes, const Mode mode, const int rounds) {
    std::vector<double> seconds{};
    seconds.reserve(static_cast<std::size_t>(rounds));
    for (int round = 0; round < rounds; ++round) seconds.push_back(one_round(bytes, mode));
    std::sort(seconds.begin(), seconds.end());
    const double median = seconds[seconds.size() / 2U];
    const double rate = static_cast<double>(bytes.size()) / median / 1e6;
    return rate;
}

} // namespace

int main(int argc, char** argv) {
    int rounds = 51;
    std::vector<const char*> files{};
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument = argv[index];
        if (argument == "--rounds" && index + 1 < argc) {
            rounds = std::max(1, std::atoi(argv[index + 1]));
            index += 1;
            continue;
        }
        files.push_back(argv[index]);
    }
    if (files.empty()) {
        std::fputs("usage: stx_json_bench [--rounds N] FILE...\n", stderr);
        return 2;
    }
    std::printf("%-24s %10s %12s %14s %10s\n", "file", "read", "read scalar", "read + values", "yyjson");
    for (const char* const path : files) {
        const std::string bytes = read_file(path);
        const double read_rate = median_megabytes_per_second(bytes, Mode::read, rounds);
        const double scalar_rate = median_megabytes_per_second(bytes, Mode::read_scalar, rounds);
        const double values_rate = median_megabytes_per_second(bytes, Mode::read_values, rounds);
#if defined(STX_JSON_BENCH_YYJSON)
        const double yyjson_rate = median_megabytes_per_second(bytes, Mode::yyjson, rounds);
        std::printf("%-24s %10.0f %12.0f %14.0f %10.0f\n", path, read_rate, scalar_rate, values_rate, yyjson_rate);
#else
        std::printf("%-24s %10.0f %12.0f %14.0f %10s\n", path, read_rate, scalar_rate, values_rate, "-");
#endif
    }
    std::printf("(MB/s, median of %d rounds; checksum %g)\n", rounds, sink);
    return 0;
}
