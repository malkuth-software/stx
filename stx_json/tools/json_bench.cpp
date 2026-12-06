// stx_json_bench: read speed on standard corpora, a tool and not a test.
//
//   stx_json_bench [--rounds N] [--only MODE] FILE...
//
// --only runs one mode (read, keep, scalar, values or yyjson) for N rounds
// and prints its rate alone, for a profiler to sample.
//
// For each file (twitter.json, citm_catalog.json and canada.json are the
// usual three; simdjson's jsonexamples/ has them) it reports the median of
// N rounds (default 51) in MB/s (10^6 bytes per second) of:
//   read            stx_json::read with the selected kernels
//   blocks          the same read into caller blocks reused every round
//                   (stx_json::Reader): the parse without the allocator
//                   and the first touch of fresh pages
//   keep            read with repeated names kept (Duplicates::keep), so
//                   without the repeated-name check, as yyjson reads
//   read scalar     the same with the scalar reference kernels
//   read + values   read, then every number through number() and every
//                   string's bytes touched (what a consumer that uses the
//                   whole document pays; simdjson and yyjson convert numbers
//                   while parsing, so this is the row to set beside theirs)
//   yyjson pool     yyjson_read_opts over its pool allocator on one buffer
//                   reused every round (the counterpart of blocks)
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
    read_keep = 4,
    read_blocks = 5,
    yyjson_pool = 6,
};

#if defined(STX_JSON_BENCH_YYJSON)
// yyjson's own pool allocator over one buffer reused every round, sized by
// yyjson_read_max_memory_usage: its counterpart of the blocks mode.
std::vector<unsigned char> yyjson_buffer{};
#endif

// The caller blocks the blocks mode reuses, sized once per file.
std::vector<char> reused_arena{};
std::vector<stx_json::detail::Chunk> reused_nodes{};

std::optional<Mode> mode_named(const std::string_view name) {
    if (name == "read") return Mode::read;
    if (name == "keep") return Mode::read_keep;
    if (name == "blocks") return Mode::read_blocks;
    if (name == "scalar") return Mode::read_scalar;
    if (name == "values") return Mode::read_values;
    if (name == "yyjson") return Mode::yyjson;
    if (name == "pool") return Mode::yyjson_pool;
    return std::nullopt;
}

std::string_view base_name(const std::string_view path) {
    const std::size_t slash = path.rfind('/');
    const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1U);
    return name;
}

// One round's seconds.
double one_round(const std::string& bytes, const Mode mode) {
    const Clock::time_point start = Clock::now();
    if (mode == Mode::read_blocks) {
        stx_json::Reader reader{};
        const stx_json::ReadFailure prepared =
            reader.prepare(bytes, stx_json::Limits{}, stx_json::Options{}, std::span<char>(reused_arena));
        if (prepared.error != stx_json::Error::none) std::abort();
        const std::size_t chunks = reader.node_block_bytes() / sizeof(stx_json::detail::Chunk);
        if (chunks > reused_nodes.size()) reused_nodes.resize(chunks);
        stx_json::Document document{};
        const std::span<std::byte> block(reinterpret_cast<std::byte*>(reused_nodes.data()),
                                         reused_nodes.size() * sizeof(stx_json::detail::Chunk));
        const stx_json::ReadFailure read_failure = reader.read(block, document);
        if (read_failure.error != stx_json::Error::none) std::abort();
        sink += static_cast<double>(document.node_count());
    } else if (mode == Mode::yyjson_pool) {
#if defined(STX_JSON_BENCH_YYJSON)
        yyjson_alc allocator{};
        if (!yyjson_alc_pool_init(&allocator, yyjson_buffer.data(), yyjson_buffer.size())) std::abort();
        yyjson_doc* const document =
            yyjson_read_opts(const_cast<char*>(bytes.data()), bytes.size(), 0, &allocator, nullptr);
        if (document == nullptr) std::abort();
        sink += static_cast<double>(yyjson_doc_get_val_count(document));
        yyjson_doc_free(document);
#endif
    } else if (mode == Mode::yyjson) {
#if defined(STX_JSON_BENCH_YYJSON)
        yyjson_doc* const document = yyjson_read(bytes.data(), bytes.size(), 0);
        if (document == nullptr) std::abort();
        sink += static_cast<double>(yyjson_doc_get_val_count(document));
        yyjson_doc_free(document);
#endif
    } else {
        stx_json::Options options{};
        if (mode == Mode::read_scalar) options.scan = stx_json::Scan::scalar;
        if (mode == Mode::read_keep) options.duplicates = stx_json::Duplicates::keep;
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
    reused_arena.assign(bytes.size() == 0U ? 1U : bytes.size(), '\0');
#if defined(STX_JSON_BENCH_YYJSON)
    yyjson_buffer.assign(yyjson_read_max_memory_usage(bytes.size(), 0), 0U);
#endif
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
    std::optional<Mode> only{};
    std::vector<const char*> files{};
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument = argv[index];
        if (argument == "--rounds" && index + 1 < argc) {
            rounds = std::max(1, std::atoi(argv[index + 1]));
            index += 1;
            continue;
        }
        if (argument == "--only" && index + 1 < argc) {
            only = mode_named(argv[index + 1]);
            if (!only.has_value()) {
                std::fputs("stx_json_bench: --only takes read, blocks, keep, scalar, values or yyjson\n", stderr);
                return 2;
            }
            index += 1;
            continue;
        }
        files.push_back(argv[index]);
    }
    if (files.empty()) {
        std::fputs("usage: stx_json_bench [--rounds N] [--only MODE] FILE...\n", stderr);
        return 2;
    }
    if (only.has_value()) {
        for (const char* const path : files) {
            const std::string bytes = read_file(path);
            const double rate = median_megabytes_per_second(bytes, *only, rounds);
            std::printf("%-20s %10.0f\n", std::string(base_name(path)).c_str(), rate);
        }
        return 0;
    }
    // Every round times each mode once, in turn, so load from elsewhere on
    // the machine falls on all of them alike; a mode's rate is its best
    // round (the least disturbed), with its median beside it.
#if defined(STX_JSON_BENCH_YYJSON)
    const std::vector<Mode> modes{Mode::read,        Mode::read_blocks, Mode::read_keep,  Mode::read_scalar,
                                  Mode::read_values, Mode::yyjson,      Mode::yyjson_pool};
    const std::vector<std::string_view> titles{"read", "blocks", "keep", "scalar", "values", "yyjson", "yy pool"};
#else
    const std::vector<Mode> modes{Mode::read, Mode::read_blocks, Mode::read_keep, Mode::read_scalar,
                                  Mode::read_values};
    const std::vector<std::string_view> titles{"read", "blocks", "keep", "scalar", "values"};
#endif
    std::printf("%-18s", "file");
    for (const std::string_view title : titles) std::printf(" %15s", std::string(title).c_str());
    std::printf("\n");
    for (const char* const path : files) {
        const std::string bytes = read_file(path);
        reused_arena.assign(bytes.size() == 0U ? 1U : bytes.size(), '\0');
#if defined(STX_JSON_BENCH_YYJSON)
        yyjson_buffer.assign(yyjson_read_max_memory_usage(bytes.size(), 0), 0U);
#endif
        std::vector<std::vector<double>> seconds(modes.size());
        for (int round = 0; round < rounds; ++round) {
            for (std::size_t mode = 0U; mode < modes.size(); ++mode) {
                seconds[mode].push_back(one_round(bytes, modes[mode]));
            }
        }
        std::printf("%-18s", std::string(base_name(path)).c_str());
        for (std::vector<double>& times : seconds) {
            std::sort(times.begin(), times.end());
            const double best = static_cast<double>(bytes.size()) / times.front() / 1e6;
            const double median = static_cast<double>(bytes.size()) / times[times.size() / 2U] / 1e6;
            std::printf(" %7.0f (%5.0f)", best, median);
        }
        std::printf("\n");
    }
    std::printf("(MB/s: best of %d interleaved rounds, median in brackets; checksum %g)\n", rounds, sink);
    return 0;
}
