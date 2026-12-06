#pragma once

// Number text to values, for Document's queries. Every function takes text
// the reader has already checked against RFC 8259's number grammar
// (-?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?) and is pure: no
// allocation, no state, no host call.
//
// read_double is correctly rounded (round to nearest, ties to even) for
// every input, subnormals and signed zero included, in three steps chosen
// by the text (number.cpp):
//   1. exact: at most 19 significant digits forming w <= 2^53 with a power
//      of ten from 10^-22 to 10^22, all exactly representable, so one IEEE
//      multiply or divide rounds once (Clinger's fast path);
//   2. Eisel-Lemire: the 19 leading significant digits times a 128-bit
//      power of five (pow5_table.inc). With at most 19 digits the product
//      decides the rounding for every input (Mushtak and Lemire, 2023);
//      with more, the step runs for w and w + 1 and is taken when both give
//      the same double;
//   3. otherwise exact big-integer arithmetic on the first 769 significant
//      digits (a sticky digit standing for any nonzero rest; 767 decide
//      every double): the quotient's 53 bits and its remainder, compared
//      with half the divisor.
// The model of all three, run against Python's correctly rounded float()
// over 600,000 texts (random bits in several printed forms, random digit
// strings, and exact midpoints between doubles with their neighbours),
// agreed on every one; tests/json_number_tests.cpp keeps the class tests.

#include <cstdint>
#include <optional>
#include <string_view>

namespace stx_json::detail {

// An integer written without fraction or exponent, when it fits.
[[nodiscard]] std::optional<std::int64_t> read_signed(std::string_view text) noexcept;
[[nodiscard]] std::optional<std::uint64_t> read_unsigned(std::string_view text) noexcept;

// The correctly rounded double; none when the magnitude rounds past the
// largest finite double.
[[nodiscard]] std::optional<double> read_double(std::string_view text) noexcept;

} // namespace stx_json::detail
