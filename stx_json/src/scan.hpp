#pragma once

// The reader's two byte kernels, each with a scalar reference and a 128-bit
// vector form (SSE2 on x86-64, NEON on arm64; elsewhere the vector form is
// the reference). The reader is a template over the kernel set, chosen once
// per read (reader.cpp), so neither kernel is called through a pointer and
// neither decides its form inside its loop.
//
// - copy_count copies the input into the arena and counts, in the same
//   pass, the bytes that can introduce a node ('[', '{', ',', ':') and the
//   colons among them (each member name is followed by one). Bytes inside
//   strings are counted too: the counts are upper bounds, which is all the
//   node block's size needs (json.hpp, step 1).
// - string_run finds, from `start`, the first byte that ends a string's
//   plain run: '"', '\\', a byte below 0x20 or a byte at or above 0x80. The
//   reader handles that byte itself (the end of the string, an escape, a
//   refusal, or a UTF-8 sequence to validate).
// Both forms give the same answer for every input; the fuzz target reads
// every input with both and compares the documents.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define STX_JSON_VECTOR_SSE2 1
#elif defined(__ARM_NEON) || defined(_M_ARM64)
#include <arm_neon.h>
#define STX_JSON_VECTOR_NEON 1
#endif

namespace stx_json::detail {

struct StructureCount final {
    // Bytes that are '[', '{', ',' or ':'.
    std::size_t node_bytes{0U};
    // Bytes that are ':'.
    std::size_t colon_bytes{0U};
};

[[nodiscard]] inline bool ends_plain_run(const unsigned char byte) noexcept {
    const bool ends = byte == '"' || byte == '\\' || byte < 0x20U || byte >= 0x80U;
    return ends;
}

// The scalar reference kernels.
struct ScalarScan final {
    // Requirement: [source, source + count) and [destination, destination +
    // count) do not overlap.
    [[nodiscard]] static StructureCount copy_count(const char* const source, char* const destination,
                                                   const std::size_t count) noexcept {
        StructureCount counted{};
        for (std::size_t index = 0U; index < count; ++index) {
            const char byte = source[index];
            destination[index] = byte;
            const bool colon = byte == ':';
            const bool introduces = byte == '[' || byte == '{' || byte == ',' || colon;
            counted.node_bytes += introduces ? 1U : 0U;
            counted.colon_bytes += colon ? 1U : 0U;
        }
        return counted;
    }

    // The first index in [start, end) whose byte ends a plain run, or end.
    [[nodiscard]] static std::size_t string_run(const char* const bytes, const std::size_t start,
                                                const std::size_t end) noexcept {
        std::size_t at = start;
        while (at < end && !ends_plain_run(static_cast<unsigned char>(bytes[at]))) ++at;
        return at;
    }
};

#if defined(STX_JSON_VECTOR_SSE2)

// SSE2: sixteen bytes per step. Counts accumulate in byte lanes for at most
// 255 steps (a lane cannot pass 255), then fold into the totals.
struct VectorScan final {
    [[nodiscard]] static StructureCount copy_count(const char* const source, char* const destination,
                                                   const std::size_t count) noexcept {
        StructureCount counted{};
        const __m128i open_square = _mm_set1_epi8('[');
        const __m128i open_curly = _mm_set1_epi8('{');
        const __m128i comma = _mm_set1_epi8(',');
        const __m128i colon = _mm_set1_epi8(':');
        const __m128i zero = _mm_setzero_si128();
        const std::size_t whole = count - count % 16U;
        std::size_t at = 0U;
        while (at < whole) {
            const std::size_t steps_left = (whole - at) / 16U;
            const std::size_t steps = steps_left < 255U ? steps_left : 255U;
            __m128i node_lanes = zero;
            __m128i colon_lanes = zero;
            for (std::size_t step = 0U; step < steps; ++step) {
                const __m128i block = _mm_loadu_si128(reinterpret_cast<const __m128i*>(source + at));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(destination + at), block);
                const __m128i is_colon = _mm_cmpeq_epi8(block, colon);
                const __m128i is_open = _mm_or_si128(_mm_cmpeq_epi8(block, open_square),
                                                     _mm_cmpeq_epi8(block, open_curly));
                const __m128i is_node = _mm_or_si128(_mm_or_si128(is_open, _mm_cmpeq_epi8(block, comma)), is_colon);
                // A matching lane is 0xFF (-1): subtracting it adds one.
                node_lanes = _mm_sub_epi8(node_lanes, is_node);
                colon_lanes = _mm_sub_epi8(colon_lanes, is_colon);
                at += 16U;
            }
            const __m128i node_sums = _mm_sad_epu8(node_lanes, zero);
            const __m128i colon_sums = _mm_sad_epu8(colon_lanes, zero);
            counted.node_bytes += static_cast<std::size_t>(_mm_cvtsi128_si64(node_sums)) +
                                  static_cast<std::size_t>(_mm_cvtsi128_si64(_mm_unpackhi_epi64(node_sums, node_sums)));
            counted.colon_bytes +=
                static_cast<std::size_t>(_mm_cvtsi128_si64(colon_sums)) +
                static_cast<std::size_t>(_mm_cvtsi128_si64(_mm_unpackhi_epi64(colon_sums, colon_sums)));
        }
        const StructureCount tail = ScalarScan::copy_count(source + whole, destination + whole, count - whole);
        counted.node_bytes += tail.node_bytes;
        counted.colon_bytes += tail.colon_bytes;
        return counted;
    }

    [[nodiscard]] static std::size_t string_run(const char* const bytes, const std::size_t start,
                                                const std::size_t end) noexcept {
        const __m128i quote = _mm_set1_epi8('"');
        const __m128i backslash = _mm_set1_epi8('\\');
        // Signed: a byte at or above 0x80 is negative, so below 0x20 too.
        const __m128i plain_floor = _mm_set1_epi8(0x20);
        std::size_t at = start;
        while (end - at >= 16U) {
            const __m128i block = _mm_loadu_si128(reinterpret_cast<const __m128i*>(bytes + at));
            const __m128i stops = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(block, quote),
                                                            _mm_cmpeq_epi8(block, backslash)),
                                               _mm_cmplt_epi8(block, plain_floor));
            const unsigned int mask = static_cast<unsigned int>(_mm_movemask_epi8(stops));
            if (mask != 0U) {
                const std::size_t found = at + static_cast<std::size_t>(std::countr_zero(mask));
                return found;
            }
            at += 16U;
        }
        const std::size_t found = ScalarScan::string_run(bytes, at, end);
        return found;
    }
};

#elif defined(STX_JSON_VECTOR_NEON)

// NEON: sixteen bytes per step, as the SSE2 form.
struct VectorScan final {
    [[nodiscard]] static StructureCount copy_count(const char* const source, char* const destination,
                                                   const std::size_t count) noexcept {
        StructureCount counted{};
        const uint8x16_t open_square = vdupq_n_u8('[');
        const uint8x16_t open_curly = vdupq_n_u8('{');
        const uint8x16_t comma = vdupq_n_u8(',');
        const uint8x16_t colon = vdupq_n_u8(':');
        const std::size_t whole = count - count % 16U;
        const std::uint8_t* const from = reinterpret_cast<const std::uint8_t*>(source);
        std::uint8_t* const to = reinterpret_cast<std::uint8_t*>(destination);
        std::size_t at = 0U;
        while (at < whole) {
            const std::size_t steps_left = (whole - at) / 16U;
            const std::size_t steps = steps_left < 255U ? steps_left : 255U;
            uint8x16_t node_lanes = vdupq_n_u8(0U);
            uint8x16_t colon_lanes = vdupq_n_u8(0U);
            for (std::size_t step = 0U; step < steps; ++step) {
                const uint8x16_t block = vld1q_u8(from + at);
                vst1q_u8(to + at, block);
                const uint8x16_t is_colon = vceqq_u8(block, colon);
                const uint8x16_t is_open = vorrq_u8(vceqq_u8(block, open_square), vceqq_u8(block, open_curly));
                const uint8x16_t is_node = vorrq_u8(vorrq_u8(is_open, vceqq_u8(block, comma)), is_colon);
                // A matching lane is 0xFF: subtracting it adds one.
                node_lanes = vsubq_u8(node_lanes, is_node);
                colon_lanes = vsubq_u8(colon_lanes, is_colon);
                at += 16U;
            }
            counted.node_bytes += static_cast<std::size_t>(vaddlvq_u8(node_lanes));
            counted.colon_bytes += static_cast<std::size_t>(vaddlvq_u8(colon_lanes));
        }
        const StructureCount tail = ScalarScan::copy_count(source + whole, destination + whole, count - whole);
        counted.node_bytes += tail.node_bytes;
        counted.colon_bytes += tail.colon_bytes;
        return counted;
    }

    [[nodiscard]] static std::size_t string_run(const char* const bytes, const std::size_t start,
                                                const std::size_t end) noexcept {
        const uint8x16_t quote = vdupq_n_u8('"');
        const uint8x16_t backslash = vdupq_n_u8('\\');
        // Signed: a byte at or above 0x80 is negative, so below 0x20 too.
        const int8x16_t plain_floor = vdupq_n_s8(0x20);
        const std::uint8_t* const from = reinterpret_cast<const std::uint8_t*>(bytes);
        std::size_t at = start;
        while (end - at >= 16U) {
            const uint8x16_t block = vld1q_u8(from + at);
            const uint8x16_t stops = vorrq_u8(vorrq_u8(vceqq_u8(block, quote), vceqq_u8(block, backslash)),
                                              vcltq_s8(vreinterpretq_s8_u8(block), plain_floor));
            // Four bits per byte: byte k's stop flag fills bits 4k to 4k+3.
            const uint8x8_t nibbles = vshrn_n_u16(vreinterpretq_u16_u8(stops), 4);
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(nibbles), 0);
            if (mask != 0U) {
                const std::size_t found = at + static_cast<std::size_t>(std::countr_zero(mask)) / 4U;
                return found;
            }
            at += 16U;
        }
        const std::size_t found = ScalarScan::string_run(bytes, at, end);
        return found;
    }
};

#else

// No 128-bit form on this target: the reference serves both.
using VectorScan = ScalarScan;

#endif

} // namespace stx_json::detail
