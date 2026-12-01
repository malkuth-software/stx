#include "stx_png/decoder.hpp"
#include "stx_zlib/checksum.hpp"
#include "restrict.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>

namespace stx_png {
namespace {
using stx_zlib::InflateError;
using stx_zlib::InflateOptions;
using stx_zlib::InflateResult;
using stx_zlib::InflateStatus;
using stx_zlib::InflateStream;

constexpr std::uint32_t ihdr = 0x49484452U;
constexpr std::uint32_t plte = 0x504c5445U;
constexpr std::uint32_t idat = 0x49444154U;
constexpr std::uint32_t iend = 0x49454e44U;
constexpr std::uint32_t trns = 0x74524e53U;
constexpr std::uint32_t iccp = 0x69434350U;
constexpr std::uint32_t ztxt = 0x7a545874U;
constexpr std::uint32_t itxt = 0x69545874U;
constexpr std::uint32_t text = 0x74455874U;
constexpr std::uint32_t srgb = 0x73524742U;
constexpr std::uint32_t gama = 0x67414d41U;
constexpr std::uint32_t chrm = 0x6348524dU;
// Colour chunks already seen, one bit each; every one may appear at most once,
// and sRGB excludes iCCP.
constexpr std::uint32_t seen_srgb = 1U;
constexpr std::uint32_t seen_gamma = 2U;
constexpr std::uint32_t seen_chromaticities = 4U;
constexpr std::uint32_t seen_icc = 8U;

std::uint32_t byte(std::byte value) noexcept {
    return std::to_integer<std::uint32_t>(value);
}
std::uint32_t read32(std::span<const std::byte> data, std::size_t offset) noexcept {
    const std::uint32_t value = (byte(data[offset]) << 24U) |
        (byte(data[offset + 1]) << 16U) | (byte(data[offset + 2]) << 8U) |
        byte(data[offset + 3]);
    return value;
}
std::uint32_t read16(std::span<const std::byte> data, std::size_t offset) noexcept {
    const std::uint32_t value = (byte(data[offset]) << 8U) | byte(data[offset + 1]);
    return value;
}

struct Pass final {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t dx = 1;
    std::uint32_t dy = 1;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::size_t row_bytes = 0;
};
struct Plan final {
    PngSampleLayout layout{};
    std::array<Pass, 7> passes{};
    std::uint32_t pass_count = 0;
    std::uint32_t channels = 0;
    std::uint32_t filter_stride = 0;
    // Palette shape: at most 256 entries, four expanded RGBA samples each.
    std::array<std::array<std::uint16_t, 4>, 256> palette{};
    std::uint32_t palette_count = 0;
    // The tRNS key colour of a grey (one sample) or truecolour image; none
    // without one. A palette image's tRNS is in the palette's alpha.
    std::optional<std::array<std::uint32_t, 3>> transparency{};
    std::size_t idat_begin = 0;
    std::size_t idat_end = 0;
    std::uint64_t idat_bytes = 0;
};
struct Chunk final {
    std::uint32_t type = 0;
    std::size_t data_offset = 0;
    std::size_t length = 0;
    std::size_t next = 0;
};

// Caller proves the whole chunk envelope before this descriptor is constructed.
Chunk chunk_at(std::span<const std::byte> encoded, std::size_t offset) noexcept {
    Chunk chunk{};
    chunk.type = read32(encoded, offset + 4);
    chunk.length = read32(encoded, offset);
    chunk.data_offset = offset + 8;
    chunk.next = offset + chunk.length + 12;
    return chunk;
}

bool valid_limits(const PngDecodeLimits& limits) noexcept {
    const std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max();
    const bool valid = limits.encoded_bytes < maximum && limits.pixels < maximum &&
        limits.filtered_bytes < maximum && limits.metadata_bytes < maximum &&
        limits.inflate_work.value < maximum && limits.dimension <= 0x7fffffffU;
    return valid;
}

PngDecodeError make_layout(std::span<const std::byte> header,
                          const PngDecodeLimits& limits, Plan& plan) noexcept {
    PngSampleLayout& layout = plan.layout;
    layout.width = read32(header, 0);
    layout.height = read32(header, 4);
    layout.depth = byte(header[8]);
    layout.color = byte(header[9]);
    layout.interlaced = byte(header[12]) != 0;
    const std::uint32_t depth = layout.depth;
    switch (layout.color) {
        case 0: plan.channels = 1; break;
        case 2: plan.channels = 3; break;
        case 3: plan.channels = 1; break;
        case 4: plan.channels = 2; break;
        case 6: plan.channels = 4; break;
        default: return PngDecodeError::invalid_header;
    }
    const bool packed = depth == 1 || depth == 2 || depth == 4;
    const bool valid_depth = layout.color == 3 ? (packed || depth == 8) :
        (depth == 8 || depth == 16 || (layout.color == 0 && packed));
    if (!valid_depth || layout.width == 0 || layout.height == 0 ||
        layout.width > 0x7fffffffU || layout.height > 0x7fffffffU ||
        byte(header[10]) != 0 || byte(header[11]) != 0 || byte(header[12]) > 1) {
        return PngDecodeError::invalid_header;
    }
    const std::uint64_t pixels = static_cast<std::uint64_t>(layout.width) * layout.height;
    const std::uint64_t size_max = std::numeric_limits<std::size_t>::max();
    if (layout.width > limits.dimension || layout.height > limits.dimension ||
        pixels > limits.pixels || pixels > size_max / (4 * sizeof(std::uint16_t))) {
        return PngDecodeError::resource_limit;
    }
    layout.rgba_samples = static_cast<std::size_t>(pixels * 4);
    plan.filter_stride = std::max(1U, plan.channels * depth / 8);
    constexpr std::array<std::uint32_t, 7> starts_x{0, 4, 0, 2, 0, 1, 0};
    constexpr std::array<std::uint32_t, 7> starts_y{0, 0, 4, 0, 2, 0, 1};
    constexpr std::array<std::uint32_t, 7> steps_x{8, 8, 4, 4, 2, 2, 1};
    constexpr std::array<std::uint32_t, 7> steps_y{8, 8, 8, 4, 4, 2, 2};
    const std::uint32_t count = layout.interlaced ? 7U : 1U;
    for (std::uint32_t index = 0; index < count; ++index) {
        Pass pass{};
        if (layout.interlaced) {
            pass.x = starts_x[index];
            pass.y = starts_y[index];
            pass.dx = steps_x[index];
            pass.dy = steps_y[index];
        }
        if (layout.width <= pass.x || layout.height <= pass.y) continue;
        pass.width = 1 + (layout.width - pass.x - 1) / pass.dx;
        pass.height = 1 + (layout.height - pass.y - 1) / pass.dy;
        const std::uint64_t bits = static_cast<std::uint64_t>(pass.width) * plan.channels * depth;
        const std::uint64_t row = (bits + 7) / 8;
        if (row + 1 > size_max / 2 || row + 1 > limits.filtered_bytes / pass.height) {
            return PngDecodeError::resource_limit;
        }
        const std::uint64_t pass_bytes = (row + 1) * pass.height;
        if (pass_bytes > limits.filtered_bytes - layout.filtered_bytes) {
            return PngDecodeError::resource_limit;
        }
        layout.filtered_bytes += pass_bytes;
        pass.row_bytes = static_cast<std::size_t>(row);
        layout.row_storage_bytes = std::max(layout.row_storage_bytes, 2 * (pass.row_bytes + 1));
        plan.passes[plan.pass_count] = pass;
        ++plan.pass_count;
    }
    return PngDecodeError::none;
}

// Checks PNG keywords and returns the byte after their terminating zero.
bool keyword_end(std::span<const std::byte> data, std::size_t& end) noexcept {
    bool space = true;
    for (std::size_t index = 0; index < data.size() && index <= 79; ++index) {
        const std::uint32_t value = byte(data[index]);
        if (value == 0) {
            if (index == 0 || space) return false;
            end = index + 1;
            return true;
        }
        if (value < 32 || (value > 126 && value < 161)) return false;
        if (value == 32 && space) return false;
        space = value == 32;
    }
    return false;
}

// PNG text excludes U+0000. UTF-8 additionally requires shortest encodings of
// Unicode scalar values; noncharacters and discouraged controls remain valid.
// This validates borrowed live bytes without allocation or normalization.
template<bool Unicode>
bool valid_png_text(std::span<const std::byte> data) noexcept {
    if constexpr (!Unicode) {
        const bool valid = std::find(data.begin(), data.end(), std::byte{0}) == data.end();
        return valid;
    } else {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const std::uint32_t lead = byte(data[offset]);
            ++offset;
            if (lead == 0) return false;
            if (lead < 0x80) continue;
            std::uint32_t count = 0;
            std::uint32_t lower = 0x80;
            std::uint32_t upper = 0xbf;
            if (lead >= 0xc2 && lead <= 0xdf) {
                count = 1;
            } else if (lead >= 0xe0 && lead <= 0xef) {
                count = 2;
                if (lead == 0xe0) lower = 0xa0;
                if (lead == 0xed) upper = 0x9f;
            } else if (lead >= 0xf0 && lead <= 0xf4) {
                count = 3;
                if (lead == 0xf0) lower = 0x90;
                if (lead == 0xf4) upper = 0x8f;
            } else {
                return false;
            }
            if (count > data.size() - offset) return false;
            const std::uint32_t second = byte(data[offset]);
            if (second < lower || second > upper) return false;
            ++offset;
            for (std::uint32_t index = 1; index < count; ++index) {
                const std::uint32_t continuation = byte(data[offset]);
                if (continuation < 0x80 || continuation > 0xbf) return false;
                ++offset;
            }
        }
        return true;
    }
}

// Carries an incomplete UTF-8 scalar between bounded inflate output spans.
// Latin-1 PNG text has only the NUL exclusion; UTF-8 also checks shortest
// encodings, scalar range and surrogate exclusion.
struct TextScan final {
    std::uint32_t remaining = 0;
    std::uint32_t lower = 0x80;
    std::uint32_t upper = 0xbf;

    bool accept(std::span<const std::byte> data, bool unicode) noexcept {
        if (!unicode) {
            const bool has_nul = std::find(data.begin(), data.end(), std::byte{0}) != data.end();
            return !has_nul;
        }
        for (std::byte item : data) {
            const std::uint32_t value = byte(item);
            if (value == 0) return false;
            if (remaining != 0) {
                if (value < lower || value > upper) return false;
                --remaining;
                lower = 0x80;
                upper = 0xbf;
                continue;
            }
            if (value < 0x80) continue;
            if (value >= 0xc2 && value <= 0xdf) {
                remaining = 1;
            } else if (value >= 0xe0 && value <= 0xef) {
                remaining = 2;
                if (value == 0xe0) lower = 0xa0;
                if (value == 0xed) upper = 0x9f;
            } else if (value >= 0xf0 && value <= 0xf4) {
                remaining = 3;
                if (value == 0xf0) lower = 0x90;
                if (value == 0xf4) upper = 0x8f;
            } else {
                return false;
            }
        }
        return true;
    }
};

// Parsing validates raw text once. Metadata extraction reuses that proof and
// validates only newly inflated text, avoiding a second scan of large strings.
template<bool ValidateText>
PngDecodeError metadata_field(std::uint32_t type, std::span<const std::byte> data,
                             bool& compressed, std::size_t& start) noexcept {
    compressed = false;
    start = 0;
    if (type != iccp && type != ztxt && type != itxt && type != text) {
        return PngDecodeError::none;
    }
    if (!keyword_end(data, start)) return PngDecodeError::invalid_metadata;
    if (type == text) {
        if constexpr (ValidateText) {
            if (!valid_png_text<false>(data.subspan(start))) return PngDecodeError::invalid_metadata;
        }
        return PngDecodeError::none;
    }
    if (type == iccp || type == ztxt) {
        if (start == data.size() || data[start] != std::byte{0}) {
            return PngDecodeError::invalid_metadata;
        }
        ++start;
        compressed = true;
        return PngDecodeError::none;
    }
    if (data.size() - start < 2 || byte(data[start]) > 1) {
        return PngDecodeError::invalid_metadata;
    }
    compressed = data[start] == std::byte{1};
    // PNG requires decoders to ignore this byte when compression is disabled.
    if (compressed && data[start + 1] != std::byte{0}) return PngDecodeError::invalid_metadata;
    start += 2;
    // Language-tag registry semantics remain outside this text-encoding check.
    for (std::uint32_t field = 0; field < 2; ++field) {
        const std::size_t begin = start;
        while (start < data.size() && data[start] != std::byte{0}) ++start;
        if (start == data.size()) return PngDecodeError::invalid_metadata;
        if constexpr (ValidateText) {
            if (field == 1 && !valid_png_text<true>(data.subspan(begin, start - begin))) {
                return PngDecodeError::invalid_metadata;
            }
        }
        ++start;
    }
    if constexpr (ValidateText) {
        if (!compressed && !valid_png_text<true>(data.subspan(start))) return PngDecodeError::invalid_metadata;
    }
    return PngDecodeError::none;
}

PngDecodeError parse(std::span<const std::byte> encoded,
                     const PngDecodeLimits& limits, Plan& plan) noexcept {
    if (!valid_limits(limits)) return PngDecodeError::invalid_argument;
    if (encoded.size() > limits.encoded_bytes) return PngDecodeError::resource_limit;
    constexpr std::array<std::uint32_t, 8> signature{137, 80, 78, 71, 13, 10, 26, 10};
    if (encoded.size() < signature.size()) return PngDecodeError::invalid_signature;
    for (std::size_t index = 0; index < signature.size(); ++index) {
        if (byte(encoded[index]) != signature[index]) return PngDecodeError::invalid_signature;
    }
    bool saw_header = false;
    bool saw_palette = false;
    bool saw_idat = false;
    bool saw_transparency = false;
    bool ended_idat = false;
    std::uint32_t color_flags = 0;
    std::uint64_t raw_metadata = 0;
    std::size_t offset = 8;
    std::uint32_t count = 0;
    while (offset < encoded.size()) {
        if (count == limits.chunks) return PngDecodeError::resource_limit;
        ++count;
        if (encoded.size() - offset < 12) return PngDecodeError::truncated_chunk;
        const std::uint32_t length = read32(encoded, offset);
        if (length > 0x7fffffffU || length > encoded.size() - offset - 12) {
            return PngDecodeError::truncated_chunk;
        }
        const Chunk chunk = chunk_at(encoded, offset);
        for (std::size_t index = offset + 4; index < offset + 8; ++index) {
            const std::uint32_t value = byte(encoded[index]);
            if (!((value >= 65 && value <= 90) || (value >= 97 && value <= 122))) {
                return PngDecodeError::invalid_chunk_type;
            }
        }
        if ((byte(encoded[offset + 6]) & 32U) != 0) return PngDecodeError::invalid_chunk_type;
        const std::span<const std::byte> checked = encoded.subspan(offset + 4, length + 4ULL);
        if (stx_zlib::crc32(checked) != read32(encoded, chunk.next - 4)) return PngDecodeError::crc_mismatch;
        const std::span<const std::byte> data = encoded.subspan(chunk.data_offset, chunk.length);
        if (!saw_header && chunk.type != ihdr) return PngDecodeError::invalid_order;
        if (saw_idat && chunk.type != idat) ended_idat = true;
        if ((chunk.type & 0x20000000U) != 0) {
            if (chunk.length > limits.metadata_bytes - raw_metadata) return PngDecodeError::resource_limit;
            raw_metadata += chunk.length;
            ++plan.layout.metadata_records;
            bool compressed = false;
            std::size_t start = 0;
            const PngDecodeError error = metadata_field<true>(chunk.type, data, compressed, start);
            if (error != PngDecodeError::none) return error;
        }
        switch (chunk.type) {
            case ihdr: {
                if (saw_header || length != 13) return PngDecodeError::invalid_header;
                const PngDecodeError error = make_layout(data, limits, plan);
                if (error != PngDecodeError::none) return error;
                saw_header = true;
                break;
            }
            case plte: {
                if (saw_palette || saw_idat || saw_transparency || length == 0 ||
                    length > 768 || length % 3 != 0 || plan.layout.color == 0 || plan.layout.color == 4) {
                    return PngDecodeError::invalid_palette;
                }
                plan.palette_count = length / 3;
                if (plan.layout.color == 3 && plan.palette_count > (1U << plan.layout.depth)) {
                    return PngDecodeError::invalid_palette;
                }
                for (std::uint32_t entry = 0; entry < plan.palette_count; ++entry) {
                    for (std::uint32_t channel = 0; channel < 3; ++channel) {
                        plan.palette[entry][channel] = static_cast<std::uint16_t>(byte(data[entry * 3 + channel]) * 257U);
                    }
                    plan.palette[entry][3] = 65535;
                }
                saw_palette = true;
                break;
            }
            case trns: {
                if (saw_transparency || saw_idat) return PngDecodeError::invalid_transparency;
                const std::uint32_t color = plan.layout.color;
                if (color == 3) {
                    if (!saw_palette || length == 0 || length > plan.palette_count) return PngDecodeError::invalid_transparency;
                    for (std::uint32_t entry = 0; entry < length; ++entry) {
                        plan.palette[entry][3] = static_cast<std::uint16_t>(byte(data[entry]) * 257U);
                    }
                } else {
                    const std::uint32_t values = color == 0 ? 1U : 3U;
                    if ((color != 0 && color != 2) || length != values * 2) return PngDecodeError::invalid_transparency;
                    const std::uint32_t maximum = (1U << plan.layout.depth) - 1;
                    std::array<std::uint32_t, 3> key{};
                    for (std::uint32_t channel = 0; channel < values; ++channel) {
                        key[channel] = read16(data, channel * 2);
                        if (key[channel] > maximum) return PngDecodeError::invalid_transparency;
                    }
                    plan.transparency = key;
                }
                saw_transparency = true;
                break;
            }
            case idat:
                if (ended_idat) return PngDecodeError::invalid_order;
                if (plan.layout.color == 3 && !saw_palette) return PngDecodeError::invalid_palette;
                if (!saw_idat) plan.idat_begin = offset;
                plan.idat_end = chunk.next;
                plan.idat_bytes += length;
                saw_idat = true;
                break;
            case iend:
                if (length != 0) return PngDecodeError::invalid_order;
                if (!saw_idat || plan.idat_bytes == 0) return PngDecodeError::missing_image;
                if (chunk.next != encoded.size()) return PngDecodeError::trailing_data;
                return PngDecodeError::none;
            case srgb: case gama: case chrm: case iccp: {
                std::uint32_t flag = seen_srgb;
                if (chunk.type == gama) flag = seen_gamma;
                if (chunk.type == chrm) flag = seen_chromaticities;
                if (chunk.type == iccp) flag = seen_icc;
                if (saw_palette || saw_idat || (color_flags & flag) != 0) return PngDecodeError::invalid_metadata;
                if (chunk.type == srgb && (length != 1 || byte(data[0]) > 3 || (color_flags & seen_icc) != 0)) return PngDecodeError::invalid_metadata;
                if (chunk.type == gama && (length != 4 || read32(data, 0) == 0)) return PngDecodeError::invalid_metadata;
                if (chunk.type == chrm && length != 32) return PngDecodeError::invalid_metadata;
                if (chunk.type == iccp && (color_flags & seen_srgb) != 0) return PngDecodeError::invalid_metadata;
                color_flags |= flag;
                break;
            }
            default:
                if ((chunk.type & 0x20000000U) == 0) return PngDecodeError::unknown_critical;
                break;
        }
        offset = chunk.next;
    }
    return PngDecodeError::missing_image;
}

// Live byte ranges only: unaligned addresses and exact tails are supported.
// Restricted parameters: no byte is reached through both (unfilter_up checks
// it).
void unfilter_up_bytes(std::byte* STX_PNG_RESTRICT row, const std::byte* STX_PNG_RESTRICT previous,
                       std::size_t count) noexcept {
    for (std::size_t index = 0; index < count; ++index) {
        row[index] = static_cast<std::byte>((byte(row[index]) + byte(previous[index])) & 255U);
    }
}
// Overlap rule: row and previous share no byte (asserted in debug and
// sanitizer builds); decode_image alternates two separate rows of its storage.
void unfilter_up(std::span<std::byte> row, std::span<const std::byte> previous) noexcept {
    detail::require_disjoint(row, previous);
    unfilter_up_bytes(row.data(), previous.data(), row.size());
}
std::uint32_t paeth(std::uint32_t left, std::uint32_t above, std::uint32_t corner) noexcept {
    const std::int32_t p = static_cast<std::int32_t>(left) + static_cast<std::int32_t>(above) - static_cast<std::int32_t>(corner);
    const std::int32_t a = p - static_cast<std::int32_t>(left);
    const std::int32_t b = p - static_cast<std::int32_t>(above);
    const std::int32_t c = p - static_cast<std::int32_t>(corner);
    const std::int32_t da = a < 0 ? -a : a;
    const std::int32_t db = b < 0 ? -b : b;
    const std::int32_t dc = c < 0 ? -c : c;
    if (da <= db && da <= dc) return left;
    if (db <= dc) return above;
    return corner;
}
// Restricted parameters: no byte is reached through both (unfilter_left
// checks it).
template<std::uint32_t Filter>
void unfilter_left_bytes(std::byte* STX_PNG_RESTRICT row_data, std::size_t row_size,
                         const std::byte* STX_PNG_RESTRICT previous_data, std::size_t previous_size,
                         std::uint32_t stride) noexcept {
    const std::span<std::byte> row(row_data, row_size);
    const std::span<const std::byte> previous(previous_data, previous_size);
    const std::size_t prefix = std::min<std::size_t>(stride, row.size());
    for (std::size_t index = 0; index < prefix; ++index) {
        std::uint32_t predictor = 0;
        if constexpr (Filter == 3) predictor = byte(previous[index]) / 2;
        if constexpr (Filter == 4) predictor = byte(previous[index]);
        row[index] = static_cast<std::byte>((byte(row[index]) + predictor) & 255U);
    }
    for (std::size_t index = prefix; index < row.size(); ++index) {
        const std::uint32_t left = byte(row[index - stride]);
        std::uint32_t predictor = left;
        if constexpr (Filter == 3) predictor = (left + byte(previous[index])) / 2;
        if constexpr (Filter == 4) predictor = paeth(left, byte(previous[index]), byte(previous[index - stride]));
        row[index] = static_cast<std::byte>((byte(row[index]) + predictor) & 255U);
    }
}
// Overlap rule: row and previous (empty for filter 1) share no byte
// (asserted in debug and sanitizer builds).
template<std::uint32_t Filter>
void unfilter_left(std::span<std::byte> row, std::span<const std::byte> previous,
                   std::uint32_t stride) noexcept {
    detail::require_disjoint(row, previous);
    unfilter_left_bytes<Filter>(row.data(), row.size(), previous.data(), previous.size(), stride);
}
// A 16-byte block contains independent channel-prefix sums. Each stage reads
// only the previous stage, so the compiler sees parallel additions modulo 256.
template<std::uint32_t Shift>
std::array<std::uint8_t, 16> prefix_stage(const std::array<std::uint8_t, 16>& input) noexcept {
    std::array<std::uint8_t, 16> shifted{};
    std::copy_n(input.begin(), 16 - Shift, shifted.begin() + Shift);
    std::array<std::uint8_t, 16> output{};
    for (std::uint32_t lane = 0; lane < 16; ++lane) {
        output[lane] = static_cast<std::uint8_t>(input[lane] + shifted[lane]);
    }
    return output;
}
template<std::uint32_t Stride>
void unfilter_sub(std::span<std::byte> row) noexcept {
    if (row.size() <= Stride) return;
    std::size_t index = Stride;
    for (; row.size() - index >= 16; index += 16) {
        std::array<std::uint8_t, 16> block{};
        for (std::uint32_t lane = 0; lane < 16; ++lane) block[lane] = static_cast<std::uint8_t>(row[index + lane]);
        // Seed one value per channel from the preceding reconstructed bytes.
        for (std::uint32_t lane = 0; lane < Stride; ++lane) {
            block[lane] = static_cast<std::uint8_t>(block[lane] + byte(row[index - Stride + lane]));
        }
        block = prefix_stage<Stride>(block);
        if constexpr (Stride * 2 < 16) block = prefix_stage<Stride * 2>(block);
        if constexpr (Stride * 4 < 16) block = prefix_stage<Stride * 4>(block);
        if constexpr (Stride * 8 < 16) block = prefix_stage<Stride * 8>(block);
        for (std::uint32_t lane = 0; lane < 16; ++lane) row[index + lane] = static_cast<std::byte>(block[lane]);
    }
    for (; index < row.size(); ++index) {
        row[index] = static_cast<std::byte>((byte(row[index]) + byte(row[index - Stride])) & 255U);
    }
}
void unfilter_sub_row(std::span<std::byte> row, std::uint32_t stride) noexcept {
    // Measured useful prefix widths. Other channel strides keep the original
    // recurrence: stride eight regressed, and two/three/six are not qualified.
    if (stride == 1) {
        unfilter_sub<1>(row);
        return;
    }
    if (stride == 4) {
        unfilter_sub<4>(row);
        return;
    }
    unfilter_left<1>(row, {}, stride);
}
PngDecodeError unfilter(std::uint32_t filter, std::span<std::byte> row,
                        std::span<const std::byte> previous, std::uint32_t stride) noexcept {
    switch (filter) {
        case 0: break; // Filter type 0 (None): the row is stored as it is.
        case 1: unfilter_sub_row(row, stride); break;
        case 2: unfilter_up(row, previous); break;
        case 3: unfilter_left<3>(row, previous, stride); break;
        case 4: unfilter_left<4>(row, previous, stride); break;
        default: return PngDecodeError::invalid_filter;
    }
    return PngDecodeError::none;
}

template<std::uint32_t Depth>
std::uint32_t sample(std::span<const std::byte> row, std::size_t index) noexcept {
    if constexpr (Depth == 16) {
        const std::uint32_t value = read16(row, index * 2);
        return value;
    } else if constexpr (Depth == 8) {
        const std::uint32_t value = byte(row[index]);
        return value;
    } else {
        const std::size_t bit = index * Depth;
        const std::uint32_t shift = 8 - Depth - static_cast<std::uint32_t>(bit % 8);
        const std::uint32_t value = (byte(row[bit / 8]) >> shift) & ((1U << Depth) - 1);
        return value;
    }
}

// Restricted parameters: no byte is reached through both (scatter checks it).
template<std::uint32_t Color, std::uint32_t Depth, bool Transparent>
PngDecodeError scatter_samples(const Plan& plan, const Pass& pass, std::uint32_t row_index,
                               const std::byte* STX_PNG_RESTRICT row_data, std::size_t row_size,
                               std::uint16_t* STX_PNG_RESTRICT rgba_data, std::size_t rgba_size) noexcept {
    const std::span<const std::byte> row(row_data, row_size);
    const std::span<std::uint16_t> rgba(rgba_data, rgba_size);
    constexpr std::uint32_t channels = Color == 2 ? 3 : (Color == 4 ? 2 : (Color == 6 ? 4 : 1));
    constexpr std::uint32_t scale = 65535 / ((1U << Depth) - 1);
    const std::size_t y = pass.y + row_index * pass.dy;
    std::size_t destination = (y * plan.layout.width + pass.x) * 4;
    const std::size_t destination_step = pass.dx * 4;
    // Read only by the Transparent instantiations, which select_scatter
    // chooses when the key is present.
    const std::array<std::uint32_t, 3> transparency = plan.transparency.value_or(std::array<std::uint32_t, 3>{});
    for (std::size_t x = 0; x < pass.width; ++x) {
        const std::size_t source = x * channels;
        const std::uint32_t first = sample<Depth>(row, source);
        if constexpr (Color == 3) {
            if (first >= plan.palette_count) return PngDecodeError::invalid_palette_index;
            for (std::uint32_t channel = 0; channel < 4; ++channel) rgba[destination + channel] = plan.palette[first][channel];
        } else {
            std::uint32_t red = first;
            std::uint32_t green = first;
            std::uint32_t blue = first;
            std::uint32_t alpha = 65535;
            if constexpr (Color == 2 || Color == 6) {
                green = sample<Depth>(row, source + 1);
                blue = sample<Depth>(row, source + 2);
            }
            if constexpr (Color == 4 || Color == 6) {
                alpha = sample<Depth>(row, source + channels - 1) * scale;
            } else if constexpr (Color == 0 && Transparent) {
                if (first == transparency[0]) alpha = 0;
            } else if constexpr (Color == 2 && Transparent) {
                if (red == transparency[0] && green == transparency[1] &&
                    blue == transparency[2]) alpha = 0;
            }
            rgba[destination] = static_cast<std::uint16_t>(red * scale);
            rgba[destination + 1] = static_cast<std::uint16_t>(green * scale);
            rgba[destination + 2] = static_cast<std::uint16_t>(blue * scale);
            rgba[destination + 3] = static_cast<std::uint16_t>(alpha);
        }
        destination += destination_step;
    }
    return PngDecodeError::none;
}
// Overlap rule: the filtered row and the RGBA samples share no byte
// (asserted in debug and sanitizer builds); decode_image keeps them in
// separate storage.
template<std::uint32_t Color, std::uint32_t Depth, bool Transparent>
PngDecodeError scatter(const Plan& plan, const Pass& pass, std::uint32_t row_index,
                       std::span<const std::byte> row, std::span<std::uint16_t> rgba) noexcept {
    detail::require_disjoint(row, rgba);
    const PngDecodeError scattered = scatter_samples<Color, Depth, Transparent>(plan, pass, row_index, row.data(),
                                                                               row.size(), rgba.data(), rgba.size());
    return scattered;
}
using Scatter = PngDecodeError (*)(const Plan&, const Pass&, std::uint32_t,
                                  std::span<const std::byte>, std::span<std::uint16_t>) noexcept;
template<std::uint32_t Color, bool Transparent = false>
Scatter select_depth(std::uint32_t depth) noexcept {
    if (depth == 8) return &scatter<Color, 8, Transparent>;
    if constexpr (Color != 3) {
        if (depth == 16) return &scatter<Color, 16, Transparent>;
    }
    if constexpr (Color == 0 || Color == 3) {
        if (depth == 1) return &scatter<Color, 1, Transparent>;
        if (depth == 2) return &scatter<Color, 2, Transparent>;
        if (depth == 4) return &scatter<Color, 4, Transparent>;
    }
    return nullptr;
}
Scatter select_scatter(const Plan& plan) noexcept {
    switch (plan.layout.color) {
        case 0: {
            if (plan.transparency.has_value()) {
                const Scatter transparent = select_depth<0, true>(plan.layout.depth);
                return transparent;
            }
            const Scatter selected = select_depth<0>(plan.layout.depth);
            return selected;
        }
        case 2: {
            if (plan.transparency.has_value()) {
                const Scatter transparent = select_depth<2, true>(plan.layout.depth);
                return transparent;
            }
            const Scatter selected = select_depth<2>(plan.layout.depth);
            return selected;
        }
        case 3: {
            const Scatter selected = select_depth<3>(plan.layout.depth);
            return selected;
        }
        case 4: {
            const Scatter selected = select_depth<4>(plan.layout.depth);
            return selected;
        }
        case 6: {
            const Scatter selected = select_depth<6>(plan.layout.depth);
            return selected;
        }
        default: return nullptr;
    }
}

struct IdatReader final {
    std::size_t chunk_offset = 0;
    std::size_t consumed = 0;
    bool ended = false;
};

PngDecodeError read_image_bytes(std::span<const std::byte> encoded, const Plan& plan,
    InflateStream& workspace, IdatReader& reader, std::span<std::byte> output,
    bool drain, PngDecodeResult& result) noexcept {
    std::size_t written = 0;
    while (!reader.ended && (drain || written < output.size())) {
        // Empty IDAT chunks are legal, including after the trailer.
        while (reader.chunk_offset < plan.idat_end) {
            const Chunk chunk = chunk_at(encoded, reader.chunk_offset);
            if (reader.consumed < chunk.length) break;
            reader.chunk_offset = chunk.next;
            reader.consumed = 0;
        }
        std::span<const std::byte> input{};
        bool final = true;
        if (reader.chunk_offset < plan.idat_end) {
            const Chunk chunk = chunk_at(encoded, reader.chunk_offset);
            input = encoded.subspan(chunk.data_offset + reader.consumed, chunk.length - reader.consumed);
            final = chunk.next == plan.idat_end;
        }
        const InflateResult step = workspace.process(input, output.subspan(written), final);
        reader.consumed += step.input_consumed;
        written += step.output_produced;
        result.inflate_work = step.total_work;
        result.inflate_error = step.error;
        if (step.status == InflateStatus::error) return PngDecodeError::inflate_failure;
        if (step.status == InflateStatus::stream_end) {
            reader.ended = true;
            if (step.total_input.value != plan.idat_bytes) return PngDecodeError::trailing_data;
            if (step.total_output.value != plan.layout.filtered_bytes) return PngDecodeError::invalid_filtered_size;
            break;
        }
        if (drain && step.output_produced != 0) return PngDecodeError::invalid_filtered_size;
        if (step.input_consumed == 0 && step.output_produced == 0 && step.status != InflateStatus::need_input) {
            return PngDecodeError::invalid_filtered_size;
        }
    }
    if (!drain && written != output.size()) return PngDecodeError::invalid_filtered_size;
    return PngDecodeError::none;
}

bool overlaps(std::span<const std::byte> left, std::span<const std::byte> right) noexcept {
    if (left.empty() || right.empty()) return false;
    const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(left.data());
    const std::uintptr_t b = reinterpret_cast<std::uintptr_t>(right.data());
    const bool overlap = a <= b ? b - a < left.size() : a - b < right.size();
    return overlap;
}

PngDecodeError decode_metadata(std::span<const std::byte> encoded, const PngDecodeLimits& limits,
    InflateStream& workspace, std::span<std::byte> output,
    std::span<PngMetadataRecord> records, PngDecodeResult& result) noexcept {
    std::size_t offset = 8;
    std::size_t record_index = 0;
    while (offset < encoded.size()) {
        const Chunk chunk = chunk_at(encoded, offset);
        offset = chunk.next;
        if ((chunk.type & 0x20000000U) == 0) continue;
        PngMetadataRecord record{};
        record.type = chunk.type;
        record.encoded_offset = chunk.data_offset;
        record.encoded_length = chunk.length;
        const std::span<const std::byte> data = encoded.subspan(chunk.data_offset, chunk.length);
        std::size_t start = 0;
        const PngDecodeError field_error = metadata_field<false>(chunk.type, data, record.compressed, start);
        if (field_error != PngDecodeError::none) return field_error;
        if (record.compressed) {
            InflateOptions options{};
            options.limits.input_bytes.value = chunk.length - start;
            options.limits.output_bytes.value = limits.metadata_bytes - result.metadata_bytes;
            options.limits.work.value = limits.inflate_work.value - result.inflate_work.value;
            result.inflate_error = workspace.reset(options);
            if (result.inflate_error != InflateError::none) return PngDecodeError::inflate_failure;
            const std::span<const std::byte> input = data.subspan(start);
            const InflateResult step = workspace.process(input, output.subspan(result.metadata_bytes), true);
            result.inflate_error = step.error;
            result.inflate_work.value += step.total_work.value;
            if (step.status == InflateStatus::error) return PngDecodeError::inflate_failure;
            if (step.status != InflateStatus::stream_end) return PngDecodeError::insufficient_storage;
            if (step.input_consumed != input.size()) return PngDecodeError::trailing_data;
            const std::span<const std::byte> decoded = output.subspan(result.metadata_bytes, step.output_produced);
            if (chunk.type == ztxt && !valid_png_text<false>(decoded)) return PngDecodeError::invalid_metadata;
            if (chunk.type == itxt && !valid_png_text<true>(decoded)) return PngDecodeError::invalid_metadata;
            record.decoded_offset = result.metadata_bytes;
            record.decoded_length = step.output_produced;
            result.metadata_bytes += step.output_produced;
        }
        records[record_index] = record;
        ++record_index;
    }
    return PngDecodeError::none;
}

PngDecodeError measure_metadata(std::span<const std::byte> encoded, const PngDecodeLimits& limits,
    InflateStream& workspace, std::span<std::byte> scratch, PngDecodeResult& result) noexcept {
    std::size_t offset = 8;
    while (offset < encoded.size()) {
        const Chunk chunk = chunk_at(encoded, offset);
        offset = chunk.next;
        if ((chunk.type & 0x20000000U) == 0) continue;
        const std::span<const std::byte> data = encoded.subspan(chunk.data_offset, chunk.length);
        bool compressed = false;
        std::size_t start = 0;
        const PngDecodeError field_error = metadata_field<false>(chunk.type, data, compressed, start);
        if (field_error != PngDecodeError::none) return field_error;
        if (!compressed) continue;

        InflateOptions options{};
        options.limits.input_bytes.value = chunk.length - start;
        options.limits.output_bytes.value = limits.metadata_bytes - result.metadata_bytes;
        options.limits.work.value = limits.inflate_work.value - result.inflate_work.value;
        result.inflate_error = workspace.reset(options);
        if (result.inflate_error != InflateError::none) return PngDecodeError::inflate_failure;

        const std::span<const std::byte> input = data.subspan(start);
        const std::size_t completed_bytes = result.metadata_bytes;
        const std::uint64_t completed_work = result.inflate_work.value;
        const std::size_t size_max = std::numeric_limits<std::size_t>::max();
        TextScan text_scan{};
        std::size_t consumed = 0;
        for (;;) {
            const std::span<const std::byte> pending = input.subspan(consumed);
            const InflateResult step = workspace.process(pending, scratch, true);
            result.inflate_error = step.error;
            if (step.input_consumed > pending.size() || step.output_produced > scratch.size()) {
                return PngDecodeError::inflate_failure;
            }
            if (step.total_work.value > limits.inflate_work.value - completed_work) {
                return PngDecodeError::inflate_failure;
            }
            result.inflate_work.value = completed_work + step.total_work.value;
            consumed += step.input_consumed;
            if (step.status == InflateStatus::error) return PngDecodeError::inflate_failure;
            if (step.total_output.value > limits.metadata_bytes - completed_bytes) {
                return PngDecodeError::resource_limit;
            }
            if (step.total_output.value > size_max - completed_bytes) return PngDecodeError::resource_limit;
            if (chunk.type == ztxt || chunk.type == itxt) {
                const std::span<const std::byte> decoded = scratch.first(step.output_produced);
                if (!text_scan.accept(decoded, chunk.type == itxt)) return PngDecodeError::invalid_metadata;
            }
            if (step.status == InflateStatus::stream_end) {
                if (consumed != input.size()) return PngDecodeError::trailing_data;
                if (text_scan.remaining != 0) return PngDecodeError::invalid_metadata;
                result.metadata_bytes = completed_bytes + static_cast<std::size_t>(step.total_output.value);
                break;
            }
            if (step.input_consumed == 0 && step.output_produced == 0) {
                return PngDecodeError::inflate_failure;
            }
        }
    }
    return PngDecodeError::none;
}
} // namespace

PngDecodeResult inspect_png_samples(std::span<const std::byte> encoded,
                                   PngDecodeLimits limits) noexcept {
    Plan plan{};
    PngDecodeResult result{};
    result.error = parse(encoded, limits, plan);
    if (result.error == PngDecodeError::none) result.layout = plan.layout;
    return result;
}

PngDecodeResult measure_png_samples(std::span<const std::byte> encoded,
    PngDecodeLimits limits, InflateStream& workspace, std::span<std::byte> scratch) noexcept {
    PngDecodeResult result{};
    const std::span<const InflateStream> workspace_objects(&workspace, 1);
    const std::span<const std::byte> workspace_bytes = std::as_bytes(workspace_objects);
    if (scratch.empty() || overlaps(encoded, workspace_bytes) ||
        overlaps(encoded, scratch) || overlaps(workspace_bytes, scratch)) {
        result.error = PngDecodeError::invalid_argument;
        return result;
    }
    Plan plan{};
    result.error = parse(encoded, limits, plan);
    if (result.error != PngDecodeError::none) return result;
    result.layout = plan.layout;
    result.error = measure_metadata(encoded, limits, workspace, scratch, result);
    return result;
}

namespace {

// Validation shared by both decode entries: mutually disjoint storage, the
// structural parse, and row/sample/record capacity, all before any write.
PngDecodeError prepare_decode(std::span<const std::byte> encoded, const PngDecodeLimits& limits,
    const InflateStream& workspace, std::span<const std::byte> rows,
    std::span<const std::uint16_t> rgba, std::span<const std::byte> metadata,
    std::span<const PngMetadataRecord> records, Plan& plan) noexcept {
    const std::span<const InflateStream> workspace_objects(&workspace, 1);
    const std::span<const std::byte> workspace_bytes = std::as_bytes(workspace_objects);
    const std::span<const std::byte> sample_bytes = std::as_bytes(rgba);
    const std::span<const std::byte> record_bytes = std::as_bytes(records);
    const std::array<std::span<const std::byte>, 6> buffers{
        encoded, workspace_bytes, rows, sample_bytes, metadata, record_bytes};
    for (std::size_t first = 0; first < buffers.size(); ++first) {
        for (std::size_t second = first + 1; second < buffers.size(); ++second) {
            if (overlaps(buffers[first], buffers[second])) return PngDecodeError::invalid_argument;
        }
    }
    const PngDecodeError parsed = parse(encoded, limits, plan);
    if (parsed != PngDecodeError::none) return parsed;
    if (rows.size() < plan.layout.row_storage_bytes || rgba.size() < plan.layout.rgba_samples ||
        records.size() < plan.layout.metadata_records) {
        return PngDecodeError::insufficient_storage;
    }
    return PngDecodeError::none;
}

// Reconstructs every pass into rgba, then drains the zlib trailer.
PngDecodeError decode_image(std::span<const std::byte> encoded, const PngDecodeLimits& limits,
    const Plan& plan, InflateStream& workspace, std::span<std::byte> rows,
    std::span<std::uint16_t> rgba, PngDecodeResult& result) noexcept {
    InflateOptions options{};
    options.limits.input_bytes.value = plan.idat_bytes;
    options.limits.output_bytes.value = plan.layout.filtered_bytes;
    options.limits.work = limits.inflate_work;
    result.inflate_error = workspace.reset(options);
    if (result.inflate_error != InflateError::none) return PngDecodeError::inflate_failure;
    IdatReader reader{.chunk_offset = plan.idat_begin};
    const Scatter scatter_row = select_scatter(plan);
    for (std::uint32_t index = 0; index < plan.pass_count; ++index) {
        const Pass& pass = plan.passes[index];
        std::span<std::byte> current = rows.first(pass.row_bytes + 1);
        std::span<std::byte> previous = rows.subspan(pass.row_bytes + 1, pass.row_bytes + 1);
        std::fill(previous.begin(), previous.end(), std::byte{0});
        for (std::uint32_t y = 0; y < pass.height; ++y) {
            PngDecodeError error = read_image_bytes(encoded, plan, workspace, reader, current, false, result);
            if (error != PngDecodeError::none) return error;
            error = unfilter(byte(current[0]), current.subspan(1), previous.subspan(1), plan.filter_stride);
            if (error != PngDecodeError::none) return error;
            error = scatter_row(plan, pass, y, current.subspan(1), rgba);
            if (error != PngDecodeError::none) return error;
            std::swap(current, previous);
        }
    }
    // An empty output span permits trailer consumption but no extra image byte.
    const PngDecodeError drained = read_image_bytes(encoded, plan, workspace, reader, {}, true, result);
    return drained;
}

// Records for every ancillary chunk with no decoded storage: offsets and
// lengths of decoded fields stay zero. The parse already proved each field.
// Restricted parameters: no byte is reached through both (list_metadata
// checks it).
void list_metadata_records(const std::byte* STX_PNG_RESTRICT encoded_data, std::size_t encoded_size,
                           PngMetadataRecord* STX_PNG_RESTRICT record_data, std::size_t record_count) noexcept {
    const std::span<const std::byte> encoded(encoded_data, encoded_size);
    const std::span<PngMetadataRecord> records(record_data, record_count);
    std::size_t offset = 8;
    std::size_t record_index = 0;
    while (offset < encoded.size()) {
        const Chunk chunk = chunk_at(encoded, offset);
        offset = chunk.next;
        if ((chunk.type & 0x20000000U) == 0) continue;
        PngMetadataRecord record{};
        record.type = chunk.type;
        record.encoded_offset = chunk.data_offset;
        record.encoded_length = chunk.length;
        const std::span<const std::byte> data = encoded.subspan(chunk.data_offset, chunk.length);
        std::size_t start = 0;
        const PngDecodeError field_error = metadata_field<false>(chunk.type, data, record.compressed, start);
        // Unreachable after a successful parse; the record stays uncompressed.
        if (field_error != PngDecodeError::none) record.compressed = false;
        records[record_index] = record;
        ++record_index;
    }
}
// Overlap rule: the records share no byte with the encoded image (asserted
// in debug and sanitizer builds); prepare_decode rejects overlapping caller
// buffers.
void list_metadata(std::span<const std::byte> encoded, std::span<PngMetadataRecord> records) noexcept {
    detail::require_disjoint(encoded, records);
    list_metadata_records(encoded.data(), encoded.size(), records.data(), records.size());
}

} // namespace

PngDecodeResult decode_png_samples(std::span<const std::byte> encoded,
    PngDecodeLimits limits, InflateStream& workspace, std::span<std::byte> rows,
    std::span<std::uint16_t> rgba, std::span<std::byte> metadata,
    std::span<PngMetadataRecord> records) noexcept {
    PngDecodeResult result{};
    Plan plan{};
    result.error = prepare_decode(encoded, limits, workspace, rows, rgba, metadata, records, plan);
    if (result.error != PngDecodeError::none) return result;
    result.layout = plan.layout;
    result.error = decode_image(encoded, limits, plan, workspace, rows, rgba, result);
    if (result.error != PngDecodeError::none) return result;
    result.error = decode_metadata(encoded, limits, workspace, metadata, records, result);
    return result;
}

PngDecodeResult decode_png_samples_discarding_metadata(std::span<const std::byte> encoded,
    PngDecodeLimits limits, InflateStream& workspace, std::span<std::byte> rows,
    std::span<std::uint16_t> rgba, std::span<std::byte> scratch,
    std::span<PngMetadataRecord> records) noexcept {
    PngDecodeResult result{};
    if (scratch.empty()) {
        result.error = PngDecodeError::invalid_argument;
        return result;
    }
    Plan plan{};
    result.error = prepare_decode(encoded, limits, workspace, rows, rgba, scratch, records, plan);
    if (result.error != PngDecodeError::none) return result;
    result.layout = plan.layout;
    result.error = decode_image(encoded, limits, plan, workspace, rows, rgba, result);
    if (result.error != PngDecodeError::none) return result;
    // Measurement validates each compressed field through the bounded scratch
    // with the same quotas and text checks as storing it, then forgets it.
    // Its work allowance is the whole quota, so the image's work is charged
    // against the same quota by shrinking it first.
    PngDecodeLimits remaining = limits;
    remaining.inflate_work.value = limits.inflate_work.value - result.inflate_work.value;
    PngDecodeResult measured{};
    measured.error = measure_metadata(encoded, remaining, workspace, scratch, measured);
    result.inflate_error = measured.inflate_error;
    result.inflate_work.value += measured.inflate_work.value;
    result.metadata_bytes = measured.metadata_bytes;
    result.error = measured.error;
    if (result.error != PngDecodeError::none) return result;
    list_metadata(encoded, records);
    return result;
}
} // namespace stx_png
