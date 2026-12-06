// Number text to values (src/number.hpp), by class:
// - integers at every boundary of int64 and uint64, exactly or not at all;
// - doubles correctly rounded: known hard cases with their bit patterns
//   (ties, the normal/subnormal border, the largest double and the first
//   text past it, long significands that need the exact step);
// - round trips: pseudo-random doubles of every exponent printed in the
//   shortest form, with 17 significant digits and with 40 (which takes the
//   long-significand path), each read back to the same bits;
// - where the standard library has a floating std::from_chars (correctly
//   rounded by the standard), random digit strings against it.

#include "number.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace {

using stx_json::detail::read_double;
using stx_json::detail::read_signed;
using stx_json::detail::read_unsigned;

int failures = 0;

void require(const bool condition, const std::string_view message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

std::uint64_t bits_of(const double value) { return std::bit_cast<std::uint64_t>(value); }

bool same_bits(const std::optional<double> read, const std::uint64_t expected) {
    const bool same = read.has_value() && bits_of(*read) == expected;
    return same;
}

void test_integers() {
    require(read_signed("9223372036854775807") == std::optional<std::int64_t>(INT64_MAX), "int64 max");
    require(read_signed("-9223372036854775808") == std::optional<std::int64_t>(INT64_MIN), "int64 min");
    require(!read_signed("9223372036854775808").has_value(), "past int64 max");
    require(!read_signed("-9223372036854775809").has_value(), "past int64 min");
    require(read_signed("-0") == std::optional<std::int64_t>(0), "negative zero is zero");
    require(read_unsigned("18446744073709551615") == std::optional<std::uint64_t>(UINT64_MAX), "uint64 max");
    require(!read_unsigned("18446744073709551616").has_value(), "past uint64 max");
    require(!read_unsigned("-1").has_value(), "a negative unsigned");
    require(read_unsigned("-0") == std::optional<std::uint64_t>(0U), "negative zero unsigned");
    require(!read_signed("99999999999999999999999").has_value(), "far past int64");
}

struct HardCase final {
    std::string_view text{};
    std::uint64_t bits{};
};

void test_hard_cases() {
    const HardCase cases[] = {
        {"0", 0x0000000000000000U},
        {"-0", 0x8000000000000000U},
        {"-0.0e-400", 0x8000000000000000U},
        {"1", 0x3FF0000000000000U},
        {"0.1", 0x3FB999999999999AU},
        {"1e23", 0x44B52D02C7E14AF6U},
        {"9007199254740993", 0x4340000000000000U},
        {"9007199254740995", 0x4340000000000002U},
        {"2.2250738585072011e-308", 0x000FFFFFFFFFFFFFU},
        {"2.2250738585072012e-308", 0x0010000000000000U},
        {"2.2250738585072014e-308", 0x0010000000000000U},
        {"4.9406564584124654e-324", 0x0000000000000001U},
        {"5e-324", 0x0000000000000001U},
        {"2.4703282292062327e-324", 0x0000000000000000U},
        {"2.4703282292062328e-324", 0x0000000000000001U},
        {"1e-400", 0x0000000000000000U},
        {"1.7976931348623157e308", 0x7FEFFFFFFFFFFFFFU},
        {"1.7976931348623158e308", 0x7FEFFFFFFFFFFFFFU},
        {"1.00000000000000011102230246251565404236316680908203125", 0x3FF0000000000000U},
        {"1.00000000000000011102230246251565404236316680908203126", 0x3FF0000000000001U},
        {"1.00000000000000033306690738754696212708950042724609375", 0x3FF0000000000002U},
        {"7.2057594037927933e16", 0x4370000000000000U},
        {"123456789012345678901234567890", 0x45F8EE90FF6C373EU},
        {"0.000000000000000000000000000000000000000000001e45", 0x3FF0000000000000U},
        {"100000000000000000000000000000000000000000000e-44", 0x3FF0000000000000U},
    };
    for (const HardCase& entry : cases) {
        require(same_bits(read_double(entry.text), entry.bits), std::string("correctly rounded: ") + std::string(entry.text));
    }
    require(!read_double("1.7976931348623159e308").has_value(), "the first text past the largest double overflows");
    require(!read_double("1e400").has_value(), "a huge exponent overflows");
    require(!read_double("-1e400").has_value(), "a huge negative exponent overflows");
    // A significand of 800 digits on a midpoint, then the same plus one far
    // digit: the sticky digit must break the tie upwards.
    const std::string midpoint = "1.00000000000000011102230246251565404236316680908203125" + std::string(800U, '0');
    require(same_bits(read_double(midpoint), 0x3FF0000000000000U), "a long midpoint rounds to even");
    require(same_bits(read_double(midpoint + "1"), 0x3FF0000000000001U), "a digit past 769 breaks the tie");
}

// xorshift64.
std::uint64_t next_random(std::uint64_t& state) {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    return state;
}

void test_round_trips() {
    std::uint64_t state = 0x9E3779B97F4A7C15U;
    int mismatches = 0;
    for (int round = 0; round < 200000; ++round) {
        const std::uint64_t bits = next_random(state) & 0xFFFFFFFFFFFFFFFFU;
        const double value = std::bit_cast<double>(bits);
        if (!std::isfinite(value)) continue;
        char text[64];
        const std::to_chars_result shortest = std::to_chars(text, text + sizeof(text), value);
        const std::optional<double> back =
            read_double(std::string_view(text, static_cast<std::size_t>(shortest.ptr - text)));
        if (!same_bits(back, bits)) ++mismatches;
        const std::to_chars_result seventeen =
            std::to_chars(text, text + sizeof(text), value, std::chars_format::scientific, 16);
        const std::optional<double> back17 =
            read_double(std::string_view(text, static_cast<std::size_t>(seventeen.ptr - text)));
        if (!same_bits(back17, bits)) ++mismatches;
        const std::to_chars_result forty =
            std::to_chars(text, text + sizeof(text), value, std::chars_format::scientific, 39);
        const std::optional<double> back40 =
            read_double(std::string_view(text, static_cast<std::size_t>(forty.ptr - text)));
        if (!same_bits(back40, bits)) ++mismatches;
    }
    require(mismatches == 0, "every printed double reads back to its bits (" + std::to_string(mismatches) + " did not)");
}

#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
void test_against_from_chars() {
    std::uint64_t state = 0xD1B54A32D192ED03U;
    int mismatches = 0;
    for (int round = 0; round < 100000; ++round) {
        std::string text{};
        const std::uint64_t digits = 1U + next_random(state) % 40U;
        text.push_back(static_cast<char>('1' + next_random(state) % 9U));
        for (std::uint64_t index = 1U; index < digits; ++index) {
            text.push_back(static_cast<char>('0' + next_random(state) % 10U));
            if (index == 1U && next_random(state) % 2U == 0U) text.push_back('.');
        }
        const std::int64_t exponent = static_cast<std::int64_t>(next_random(state) % 700U) - 350;
        text += "e" + std::to_string(exponent);
        double expected = 0.0;
        const std::from_chars_result parsed = std::from_chars(text.data(), text.data() + text.size(), expected);
        const std::optional<double> read = read_double(text);
        if (parsed.ec == std::errc::result_out_of_range) {
            // Overflow is none here; underflow is a correctly rounded zero
            // or subnormal, which from_chars may not store: skip it.
            if (exponent > 0 && read.has_value()) ++mismatches;
            continue;
        }
        if (!same_bits(read, bits_of(expected))) ++mismatches;
    }
    require(mismatches == 0, "random digit strings agree with std::from_chars (" + std::to_string(mismatches) + " did not)");
}
#endif

} // namespace

int main() {
    test_integers();
    test_hard_cases();
    test_round_trips();
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    test_against_from_chars();
#endif
    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "stx_json number tests passed\n";
    return 0;
}
