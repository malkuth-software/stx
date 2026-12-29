// Deterministic malformed-input sweeps over stx_png's four entry points
// (owner revision of decision 6A, 2026-10-20). Ported from gui_forms_tests
// tests/image/png_malformed_sweep_tests.cpp and png_test_files.hpp, which
// swept stx_png only through GUI.Forms' wrappers; the class belongs to
// stx_png (owner ruling 2026-12-28), so it is stated here against
// stx_png's own API. The downstream files stay.
//
// Seeds cover every colour type family, Adam7, palettes with tRNS, text and
// compressed metadata and colour chunks. For each seed:
//   - every truncation point is refused by every entry point;
//   - every single-bit flip of the signature, every chunk header (length and
//     type), every CRC, the non-IDAT chunk data and the first 64 IDAT bytes
//     is decoded as flipped (a flip under the CRC must be refused) and with
//     the chunk's CRC repaired, which reaches the semantic checks behind it;
//   - the entry points agree: decode never accepts what inspection refuses,
//     the storing and the discarding decodes accept the same files, and
//     measurement reports the storing decode's metadata size;
//   - every buffer handed to the decoder is the front of a larger one whose
//     guard tail must never change, so a write outside the stated storage
//     fails without sanitizers;
//   - an accepted file decodes to the same samples into storage that starts
//     all zeros and all ones, so no output depends on what the storage held.
// Negative controls run first: each predicate is shown to report a
// constructed violation.
#include "stx_png/decoder.hpp"
#include "stx_zlib/checksum.hpp"
#include "stx_zlib/deflate.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
using Bytes = std::vector<std::byte>;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void put32(Bytes& data, std::uint32_t value) {
    for (unsigned shift = 32; shift != 0; shift -= 8) {
        data.push_back(static_cast<std::byte>((value >> (shift - 8)) & 255U));
    }
}

void chunk(Bytes& data, const char* name, const Bytes& payload) {
    put32(data, static_cast<std::uint32_t>(payload.size()));
    const std::size_t begin = data.size();
    for (unsigned index = 0; index < 4; ++index) data.push_back(static_cast<std::byte>(name[index]));
    data.insert(data.end(), payload.begin(), payload.end());
    const std::span<const std::byte> checked(data.data() + begin, payload.size() + 4);
    put32(data, stx_zlib::crc32(checked));
}

Bytes deflate(const Bytes& raw) {
    std::unique_ptr<stx_zlib::DeflateStream> stream = std::make_unique<stx_zlib::DeflateStream>();
    stx_zlib::DeflateOptions options{};
    options.input_limit.value = raw.size();
    options.output_limit.value = raw.size() * 2U + 1024U;
    options.work_limit.value = 1ULL << 40U;
    require((*stream).reset(options) == stx_zlib::DeflateError::none, "deflate reset failed");
    Bytes output(static_cast<std::size_t>(options.output_limit.value));
    std::size_t consumed = 0;
    std::size_t produced = 0;
    for (;;) {
        const std::span<const std::byte> input(raw.data() + consumed, raw.size() - consumed);
        const std::span<std::byte> space(output.data() + produced, output.size() - produced);
        const stx_zlib::DeflateResult step = (*stream).process(input, space, stx_zlib::DeflateFlush::finish);
        require(step.status != stx_zlib::DeflateStatus::error, "deflate failed");
        consumed += step.input_consumed;
        produced += step.output_produced;
        if (step.status == stx_zlib::DeflateStatus::stream_end) break;
    }
    output.resize(produced);
    return output;
}

struct Format final { unsigned color = 0; unsigned depth = 0; unsigned channels = 0; };
constexpr Format grey1{0, 1, 1};
constexpr Format rgb8{2, 8, 3};
constexpr Format rgb16{2, 16, 3};
constexpr Format palette1{3, 1, 1};
constexpr Format palette8{3, 8, 1};
constexpr Format grey_alpha8{4, 8, 2};
constexpr Format rgba8{6, 8, 4};
constexpr Format rgba16{6, 16, 4};

unsigned sample_at(unsigned x, unsigned y, unsigned channel, const Format& format) {
    const unsigned mask = format.depth == 16 ? 65535U : (1U << format.depth) - 1U;
    const unsigned value = (x * 7919U + y * 104729U + channel * 3571U + x * y * 31U) & mask;
    return value;
}

unsigned predictor(unsigned filter, unsigned a, unsigned b, unsigned c) {
    if (filter == 1) return a;
    if (filter == 2) return b;
    if (filter == 3) return (a + b) / 2;
    if (filter == 4) {
        const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
        const int pa = std::abs(p - static_cast<int>(a));
        const int pb = std::abs(p - static_cast<int>(b));
        const int pc = std::abs(p - static_cast<int>(c));
        if (pa <= pb && pa <= pc) return a;
        if (pb <= pc) return b;
        return c;
    }
    return 0;
}

// Filtered scanlines with the filter type cycling through 0..4 by row, so
// every reconstruction kernel is reached.
Bytes scanlines(unsigned width, unsigned height, const Format& format, bool interlaced) {
    constexpr std::array<unsigned, 7> sx{0,4,0,2,0,1,0};
    constexpr std::array<unsigned, 7> sy{0,0,4,0,2,0,1};
    constexpr std::array<unsigned, 7> dx{8,8,4,4,2,2,1};
    constexpr std::array<unsigned, 7> dy{8,8,8,4,4,2,2};
    Bytes raw{};
    const unsigned passes = interlaced ? 7U : 1U;
    const unsigned stride = std::max(1U, format.channels * format.depth / 8U);
    unsigned row_number = 0;
    for (unsigned pass = 0; pass < passes; ++pass) {
        const unsigned start_x = interlaced ? sx[pass] : 0U;
        const unsigned start_y = interlaced ? sy[pass] : 0U;
        const unsigned step_x = interlaced ? dx[pass] : 1U;
        const unsigned step_y = interlaced ? dy[pass] : 1U;
        if (start_x >= width || start_y >= height) continue;
        const unsigned count = (width - start_x + step_x - 1U) / step_x;
        const std::size_t row_bytes = (count * format.channels * format.depth + 7U) / 8U;
        Bytes previous(row_bytes, std::byte{0});
        for (unsigned y = start_y; y < height; y += step_y) {
            Bytes row(row_bytes, std::byte{0});
            std::size_t index = 0;
            for (unsigned x = start_x; x < width; x += step_x) {
                for (unsigned channel = 0; channel < format.channels; ++channel) {
                    const unsigned value = sample_at(x, y, channel, format);
                    if (format.depth == 16) {
                        row[index * 2U] = static_cast<std::byte>(value >> 8U);
                        row[index * 2U + 1U] = static_cast<std::byte>(value & 255U);
                    } else if (format.depth == 8) {
                        row[index] = static_cast<std::byte>(value);
                    } else {
                        const std::size_t bit = index * format.depth;
                        const unsigned shift = 8U - format.depth - static_cast<unsigned>(bit % 8U);
                        row[bit / 8U] |= static_cast<std::byte>(value << shift);
                    }
                    ++index;
                }
            }
            const unsigned filter = row_number % 5U;
            ++row_number;
            raw.push_back(static_cast<std::byte>(filter));
            for (std::size_t offset = 0; offset < row_bytes; ++offset) {
                const unsigned a = offset < stride ? 0U : std::to_integer<unsigned>(row[offset - stride]);
                const unsigned b = std::to_integer<unsigned>(previous[offset]);
                const unsigned c = offset < stride ? 0U : std::to_integer<unsigned>(previous[offset - stride]);
                const unsigned current = std::to_integer<unsigned>(row[offset]);
                raw.push_back(static_cast<std::byte>((current - predictor(filter, a, b, c)) & 255U));
            }
            previous = row;
        }
    }
    return raw;
}

struct Extra final {
    const char* type = nullptr;
    Bytes payload{};
};

Bytes png_file(unsigned width, unsigned height, const Format& format, bool interlaced, std::span<const Extra> extras) {
    Bytes png{std::byte{137},std::byte{80},std::byte{78},std::byte{71},
              std::byte{13},std::byte{10},std::byte{26},std::byte{10}};
    Bytes ihdr{};
    put32(ihdr, width);
    put32(ihdr, height);
    ihdr.push_back(static_cast<std::byte>(format.depth));
    ihdr.push_back(static_cast<std::byte>(format.color));
    ihdr.push_back(std::byte{0});
    ihdr.push_back(std::byte{0});
    ihdr.push_back(interlaced ? std::byte{1} : std::byte{0});
    chunk(png, "IHDR", ihdr);
    for (const Extra& extra : extras) chunk(png, extra.type, extra.payload);
    if (format.color == 3) {
        Bytes palette{};
        Bytes alpha{};
        const unsigned entries = 1U << format.depth;
        for (unsigned index = 0; index < entries; ++index) {
            palette.push_back(static_cast<std::byte>((index * 37U) & 255U));
            palette.push_back(static_cast<std::byte>(255U - index));
            palette.push_back(static_cast<std::byte>((index * 101U) & 255U));
            alpha.push_back(static_cast<std::byte>((index * 59U) & 255U));
        }
        chunk(png, "PLTE", palette);
        chunk(png, "tRNS", alpha);
    } else if (format.color == 0) {
        Bytes key{};
        const unsigned value = sample_at(1, 1, 0, format);
        key.push_back(static_cast<std::byte>(value >> 8U));
        key.push_back(static_cast<std::byte>(value & 255U));
        chunk(png, "tRNS", key);
    } else if (format.color == 2) {
        Bytes key{};
        for (unsigned channel = 0; channel < 3; ++channel) {
            const unsigned value = sample_at(2, 1, channel, format);
            key.push_back(static_cast<std::byte>(value >> 8U));
            key.push_back(static_cast<std::byte>(value & 255U));
        }
        chunk(png, "tRNS", key);
    }
    chunk(png, "IDAT", deflate(scanlines(width, height, format, interlaced)));
    chunk(png, "IEND", {});
    return png;
}

std::uint32_t read32(const Bytes& data, std::size_t at) {
    const std::uint32_t value = (std::to_integer<std::uint32_t>(data[at]) << 24U) |
        (std::to_integer<std::uint32_t>(data[at + 1U]) << 16U) |
        (std::to_integer<std::uint32_t>(data[at + 2U]) << 8U) |
        std::to_integer<std::uint32_t>(data[at + 3U]);
    return value;
}

void write32(Bytes& data, std::size_t at, std::uint32_t value) {
    data[at] = static_cast<std::byte>(value >> 24U);
    data[at + 1U] = static_cast<std::byte>((value >> 16U) & 255U);
    data[at + 2U] = static_cast<std::byte>((value >> 8U) & 255U);
    data[at + 3U] = static_cast<std::byte>(value & 255U);
}

struct ChunkSpan final {
    std::size_t offset = 0;
    std::uint32_t length = 0;
    std::uint32_t type = 0;
};

std::vector<ChunkSpan> chunks_of(const Bytes& png) {
    std::vector<ChunkSpan> result{};
    std::size_t offset = 8;
    while (offset + 12U <= png.size()) {
        const ChunkSpan item{offset, read32(png, offset), read32(png, offset + 4U)};
        result.push_back(item);
        offset += static_cast<std::size_t>(item.length) + 12U;
    }
    return result;
}

void repair_crc(Bytes& png, const ChunkSpan& item) {
    const std::span<const std::byte> covered(png.data() + item.offset + 4U, item.length + 4U);
    write32(png, item.offset + 8U + item.length, stx_zlib::crc32(covered));
}

constexpr std::uint32_t idat = 0x49444154U;

// Each buffer is `size` live elements followed by a guard tail of `guard`
// elements holding `mark`; only the live front is handed to the decoder.
constexpr std::size_t guard = 32U;
constexpr std::byte byte_mark{0x5A};
constexpr std::uint16_t sample_mark = 0xA55AU;
constexpr std::size_t row_bytes = 4096U;
constexpr std::size_t sample_count = 64U * 64U * 4U;
constexpr std::size_t metadata_bytes = 1U << 16U;
constexpr std::size_t scratch_bytes = 512U;
constexpr std::size_t record_count = 16U;

struct Storage final {
    std::unique_ptr<stx_zlib::InflateStream> workspace = std::make_unique<stx_zlib::InflateStream>();
    Bytes rows = Bytes(row_bytes + guard, byte_mark);
    std::vector<std::uint16_t> samples = std::vector<std::uint16_t>(sample_count + guard, sample_mark);
    Bytes metadata = Bytes(metadata_bytes + guard, byte_mark);
    Bytes scratch = Bytes(scratch_bytes + guard, byte_mark);
    std::vector<stx_png::PngMetadataRecord> records = std::vector<stx_png::PngMetadataRecord>(record_count + 1U);
    std::vector<std::uint16_t> first_samples = std::vector<std::uint16_t>(sample_count);
};

bool bytes_guarded(const Bytes& buffer, std::size_t live) {
    for (std::size_t at = live; at < buffer.size(); ++at) {
        if (buffer[at] != byte_mark) return false;
    }
    return true;
}

bool samples_guarded(const std::vector<std::uint16_t>& buffer) {
    for (std::size_t at = sample_count; at < buffer.size(); ++at) {
        if (buffer[at] != sample_mark) return false;
    }
    return true;
}

// The record past the live ones keeps its default state.
bool record_guarded(const std::vector<stx_png::PngMetadataRecord>& records) {
    const stx_png::PngMetadataRecord& tail = records[record_count];
    const bool result = tail.type == 0U && tail.encoded_offset == 0U && tail.encoded_length == 0U &&
        !tail.compressed && tail.decoded_offset == 0U && tail.decoded_length == 0U;
    return result;
}

bool storage_guarded(const Storage& storage) {
    const bool result = bytes_guarded(storage.rows, row_bytes) && samples_guarded(storage.samples) &&
        bytes_guarded(storage.metadata, metadata_bytes) && bytes_guarded(storage.scratch, scratch_bytes) &&
        record_guarded(storage.records);
    return result;
}

// Small limits so a corrupted size cannot demand large storage.
stx_png::PngDecodeLimits sweep_limits() {
    stx_png::PngDecodeLimits limits{};
    limits.dimension = 64;
    limits.pixels = 64U * 64U;
    limits.filtered_bytes = 64U * 64U * 8U + 64U * 7U;
    limits.metadata_bytes = 1U << 16U;
    limits.inflate_work.value = 1ULL << 26U;
    limits.chunks = 64;
    return limits;
}

stx_png::PngDecodeResult decode_stored(const Bytes& png, Storage& storage) {
    const std::span<std::byte> rows(storage.rows.data(), row_bytes);
    const std::span<std::uint16_t> samples(storage.samples.data(), sample_count);
    const std::span<std::byte> metadata(storage.metadata.data(), metadata_bytes);
    const std::span<stx_png::PngMetadataRecord> records(storage.records.data(), record_count);
    const stx_png::PngDecodeResult result = stx_png::decode_png_samples(png, sweep_limits(), *storage.workspace,
        rows, samples, metadata, records);
    return result;
}

// The agreement property between the entry points, given their results.
bool entry_points_agree(const stx_png::PngDecodeResult& inspected, const stx_png::PngDecodeResult& stored,
                        const stx_png::PngDecodeResult& discarded, const stx_png::PngDecodeResult& measured) {
    const bool stored_ok = stored.error == stx_png::PngDecodeError::none;
    const bool discarded_ok = discarded.error == stx_png::PngDecodeError::none;
    if (stored_ok && inspected.error != stx_png::PngDecodeError::none) return false;
    if (stored_ok != discarded_ok) return false;
    if (stored_ok && (measured.error != stx_png::PngDecodeError::none ||
                      measured.metadata_bytes != stored.metadata_bytes)) return false;
    return true;
}

// The live samples an accepted decode wrote.
std::size_t live_samples(const stx_png::PngDecodeResult& result) {
    const std::size_t count = result.layout.rgba_samples;
    return count;
}

// Runs every entry point; returns whether the strict decode succeeded.
bool decode_all(const Bytes& png, Storage& storage, std::uint64_t& decodes) {
    const stx_png::PngDecodeLimits limits = sweep_limits();
    const std::span<std::byte> rows(storage.rows.data(), row_bytes);
    const std::span<std::uint16_t> samples(storage.samples.data(), sample_count);
    const std::span<std::byte> scratch(storage.scratch.data(), scratch_bytes);
    const std::span<stx_png::PngMetadataRecord> records(storage.records.data(), record_count);
    const stx_png::PngDecodeResult inspected = stx_png::inspect_png_samples(png, limits);
    std::fill(samples.begin(), samples.end(), std::uint16_t{0});
    const stx_png::PngDecodeResult stored = decode_stored(png, storage);
    const stx_png::PngDecodeResult discarded = stx_png::decode_png_samples_discarding_metadata(png, limits,
        *storage.workspace, rows, samples, scratch, records);
    const stx_png::PngDecodeResult measured = stx_png::measure_png_samples(png, limits, *storage.workspace, scratch);
    decodes += 4U;
    require(entry_points_agree(inspected, stored, discarded, measured), "the entry points disagree");
    require(storage_guarded(storage), "a decode wrote past the storage it was given");
    const bool accepted = stored.error == stx_png::PngDecodeError::none;
    if (accepted) {
        // The same file into storage that starts all ones: the same samples.
        const std::size_t count = live_samples(stored);
        require(count <= sample_count, "accepted layout exceeds the storage");
        std::fill(samples.begin(), samples.end(), std::uint16_t{0});
        const stx_png::PngDecodeResult zeros = decode_stored(png, storage);
        std::copy(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(count), storage.first_samples.begin());
        std::fill(samples.begin(), samples.end(), std::uint16_t{0xFFFF});
        const stx_png::PngDecodeResult ones = decode_stored(png, storage);
        decodes += 2U;
        require(zeros.error == stx_png::PngDecodeError::none && ones.error == stx_png::PngDecodeError::none,
                "an accepted file is refused on a second decode");
        require(std::equal(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(count),
                           storage.first_samples.begin()), "decoded samples depend on the storage's old contents");
        require(storage_guarded(storage), "a decode wrote past the storage it was given");
    }
    return accepted;
}

std::vector<Bytes> make_seeds() {
    std::vector<Bytes> seeds{};
    std::array<Extra, 4> metadata{{
        {"gAMA", Bytes{}},
        {"cHRM", Bytes{}},
        {"tEXt", Bytes{std::byte{'k'}, std::byte{0}, std::byte{'v'}}},
        {"zTXt", Bytes{}}}};
    put32(metadata[0].payload, 45455U);
    const std::array<std::uint32_t, 8> chromaticities{31270U, 32900U, 64000U, 33000U, 30000U, 60000U, 15000U, 6000U};
    for (const std::uint32_t value : chromaticities) put32(metadata[1].payload, value);
    Bytes compressed_text{std::byte{'z'}, std::byte{0}, std::byte{0}};
    const Bytes body = deflate(Bytes(200, std::byte{'t'}));
    compressed_text.insert(compressed_text.end(), body.begin(), body.end());
    metadata[3].payload = compressed_text;
    // An iCCP payload: keyword "p", method 0 and a small compressed body. The
    // body is not a valid ICC profile; stx_png does not interpret one.
    std::array<Extra, 1> icc{{{"iCCP", Bytes{std::byte{'p'}, std::byte{0}, std::byte{0}}}}};
    const Bytes profile = deflate(Bytes(128, std::byte{0x41}));
    icc[0].payload.insert(icc[0].payload.end(), profile.begin(), profile.end());
    seeds.push_back(png_file(9, 7, rgba8, false, metadata));
    seeds.push_back(png_file(11, 5, rgba16, true, {}));
    seeds.push_back(png_file(13, 6, palette1, false, {}));
    seeds.push_back(png_file(8, 8, palette8, true, {}));
    seeds.push_back(png_file(10, 3, grey1, false, {}));
    seeds.push_back(png_file(6, 6, rgb16, false, {}));
    seeds.push_back(png_file(7, 9, grey_alpha8, true, {}));
    seeds.push_back(png_file(5, 5, rgb8, false, icc));
    return seeds;
}

// Each predicate reports a violation it is built to see.
void negative_controls(const std::vector<Bytes>& seeds, Storage& storage) {
    std::uint64_t decodes = 0;
    // The truncation predicate is "accepted": the whole seed is, so a sweep
    // in which every prefix is refused does not come from a decoder that
    // refuses everything.
    require(decode_all(seeds[0], storage, decodes), "control: the seed is accepted");
    // A guard write is seen, in each buffer.
    storage.rows[row_bytes] = std::byte{0};
    require(!storage_guarded(storage), "control: a write past the rows goes unseen");
    storage.rows[row_bytes] = byte_mark;
    storage.samples[sample_count] = 0U;
    require(!storage_guarded(storage), "control: a write past the samples goes unseen");
    storage.samples[sample_count] = sample_mark;
    storage.metadata[metadata_bytes] = std::byte{0};
    require(!storage_guarded(storage), "control: a write past the metadata goes unseen");
    storage.metadata[metadata_bytes] = byte_mark;
    storage.scratch[scratch_bytes] = std::byte{0};
    require(!storage_guarded(storage), "control: a write past the scratch goes unseen");
    storage.scratch[scratch_bytes] = byte_mark;
    storage.records[record_count].type = 1U;
    require(!storage_guarded(storage), "control: a write past the records goes unseen");
    storage.records[record_count].type = 0U;
    require(storage_guarded(storage), "control: the restored guards hold");
    // Disagreeing entry points are seen.
    stx_png::PngDecodeResult accepted{};
    stx_png::PngDecodeResult refused{};
    refused.error = stx_png::PngDecodeError::crc_mismatch;
    require(entry_points_agree(accepted, accepted, accepted, accepted), "control: agreeing results agree");
    require(!entry_points_agree(refused, accepted, accepted, accepted), "control: decode over a refused inspection");
    require(!entry_points_agree(accepted, accepted, refused, accepted), "control: storing and discarding differ");
    stx_png::PngDecodeResult larger = accepted;
    larger.metadata_bytes = 1U;
    require(!entry_points_agree(accepted, accepted, accepted, larger), "control: measurement differs from decode");
    // A flip under the CRC is refused only because of the CRC: with the CRC
    // repaired, a flip of gAMA's value is accepted, so "covered flips are
    // refused" tests the CRC and not some other refusal.
    const std::vector<ChunkSpan> chunks = chunks_of(seeds[0]);
    require(chunks.size() > 1U && chunks[1].type == 0x67414D41U, "control: the second chunk is gAMA");
    Bytes flipped = seeds[0];
    flipped[chunks[1].offset + 8U + 3U] ^= std::byte{1};
    require(!decode_all(flipped, storage, decodes), "control: a flipped gAMA passes its CRC");
    repair_crc(flipped, chunks[1]);
    require(decode_all(flipped, storage, decodes), "control: a repaired gAMA is refused for another reason");
}

void sweep(const Bytes& seed, Storage& storage, std::uint64_t& decodes) {
    require(decode_all(seed, storage, decodes), "seed refused");
    for (std::size_t length = 0; length < seed.size(); ++length) {
        const Bytes prefix(seed.begin(), seed.begin() + static_cast<std::ptrdiff_t>(length));
        require(!decode_all(prefix, storage, decodes), "truncated PNG accepted");
    }
    const std::vector<ChunkSpan> chunks = chunks_of(seed);
    Bytes flipped = seed;
    // Signature bytes: no repair applies.
    for (std::size_t at = 0; at < 8U; ++at) {
        for (unsigned bit = 0; bit < 8U; ++bit) {
            const std::byte mask = static_cast<std::byte>(1U << bit);
            flipped[at] ^= mask;
            require(!decode_all(flipped, storage, decodes), "flipped signature accepted");
            flipped[at] ^= mask;
        }
    }
    for (const ChunkSpan& item : chunks) {
        const std::size_t data_end = item.offset + 8U + item.length;
        const std::size_t data_limit = item.type == idat ? std::min<std::size_t>(data_end, item.offset + 8U + 64U)
                                                         : data_end;
        std::vector<std::size_t> positions{};
        for (std::size_t at = item.offset; at < data_limit; ++at) positions.push_back(at);
        for (std::size_t at = data_end; at < data_end + 4U; ++at) positions.push_back(at);
        for (const std::size_t at : positions) {
            for (unsigned bit = 0; bit < 8U; ++bit) {
                const std::byte mask = static_cast<std::byte>(1U << bit);
                flipped[at] ^= mask;
                const bool accepted = decode_all(flipped, storage, decodes);
                // A flip covered by the CRC (type and data) must be refused.
                const bool covered = at >= item.offset + 4U && at < data_end;
                if (covered) require(!accepted, "CRC did not refuse a flipped chunk");
                if (at >= data_end) require(!accepted, "flipped CRC accepted");
                // Repair the CRC to reach the checks behind it (type and data
                // flips; a length flip moves the envelope instead).
                if (covered) {
                    Bytes repaired = flipped;
                    repair_crc(repaired, item);
                    static_cast<void>(decode_all(repaired, storage, decodes));
                }
                flipped[at] ^= mask;
            }
        }
    }
}

} // namespace

int main() {
    try {
        const std::vector<Bytes> seeds = make_seeds();
        std::unique_ptr<Storage> storage = std::make_unique<Storage>();
        negative_controls(seeds, *storage);
        std::uint64_t decodes = 0;
        for (const Bytes& seed : seeds) sweep(seed, *storage, decodes);
        std::printf("stx_png malformed_sweep: %zu seeds, %llu decodes\n", seeds.size(),
                    static_cast<unsigned long long>(decodes));
    } catch (const std::exception& error) {
        std::cerr << "stx_png malformed_sweep: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
