#include "number.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace stx_json::detail {

namespace {

#include "pow5_table.inc"

// ---- the decimal form of the text -------------------------------------------

// The text as significant digits and a power of ten: value = (sign)
// digits x 10^exponent, the digits without leading zeros.
struct Decimal final {
    bool negative{false};
    // The significant digits: the integer and fraction digits as one run,
    // from the first nonzero one, in `text` positions (the fraction's point
    // skipped while reading).
    std::string_view integer_digits{};
    std::string_view fraction_digits{};
    // How many leading zeros of integer_digits + fraction_digits to skip.
    std::size_t leading_zeros{0U};
    // Significant digits after the leading zeros.
    std::size_t significant{0U};
    // The decimal exponent as written, clamped to +-exponent_clamp, minus
    // the fraction's digit count.
    std::int64_t exponent{0};
};

// Exponents beyond this change nothing: any nonzero value times 10^1e6 is
// past every double, or below half the least subnormal.
constexpr std::int64_t exponent_clamp = 1000000;

[[nodiscard]] bool decimal_digit(const char character) noexcept {
    const bool digit = character >= '0' && character <= '9';
    return digit;
}

// The digit at significant-digit position `position` (counting the
// leading zeros) of integer_digits + fraction_digits.
[[nodiscard]] unsigned int digit_at(const Decimal& decimal, const std::size_t position) noexcept {
    const std::size_t integer_count = decimal.integer_digits.size();
    const char character = position < integer_count ? decimal.integer_digits[position]
                                                    : decimal.fraction_digits[position - integer_count];
    const unsigned int digit = static_cast<unsigned int>(character - '0');
    return digit;
}

[[nodiscard]] Decimal split(const std::string_view text) noexcept {
    Decimal decimal{};
    std::size_t at = 0U;
    if (at < text.size() && text[at] == '-') {
        decimal.negative = true;
        at += 1U;
    }
    const std::size_t integer_start = at;
    while (at < text.size() && decimal_digit(text[at])) at += 1U;
    decimal.integer_digits = text.substr(integer_start, at - integer_start);
    if (at < text.size() && text[at] == '.') {
        at += 1U;
        const std::size_t fraction_start = at;
        while (at < text.size() && decimal_digit(text[at])) at += 1U;
        decimal.fraction_digits = text.substr(fraction_start, at - fraction_start);
    }
    std::int64_t written_exponent = 0;
    if (at < text.size() && (text[at] == 'e' || text[at] == 'E')) {
        at += 1U;
        bool exponent_negative = false;
        if (at < text.size() && (text[at] == '+' || text[at] == '-')) {
            exponent_negative = text[at] == '-';
            at += 1U;
        }
        while (at < text.size() && decimal_digit(text[at])) {
            if (written_exponent < exponent_clamp) {
                written_exponent = written_exponent * 10 + static_cast<std::int64_t>(text[at] - '0');
            }
            at += 1U;
        }
        if (written_exponent > exponent_clamp) written_exponent = exponent_clamp;
        if (exponent_negative) written_exponent = -written_exponent;
    }
    const std::size_t total = decimal.integer_digits.size() + decimal.fraction_digits.size();
    std::size_t zeros = 0U;
    while (zeros < total && digit_at(decimal, zeros) == 0U) zeros += 1U;
    decimal.leading_zeros = zeros;
    decimal.significant = total - zeros;
    // The fraction's length is bounded by the reader's number limit, far
    // below 2^62, so the subtraction cannot overflow.
    decimal.exponent = written_exponent - static_cast<std::int64_t>(decimal.fraction_digits.size());
    return decimal;
}

[[nodiscard]] double assemble(const std::uint64_t mantissa, const std::uint64_t biased_exponent,
                              const bool negative) noexcept {
    const std::uint64_t bits = mantissa | (biased_exponent << 52U) | (negative ? (std::uint64_t{1} << 63U) : 0U);
    const double value = std::bit_cast<double>(bits);
    return value;
}

// ---- step 1: exact ----------------------------------------------------------

constexpr std::array<double, 23> exact_powers_of_ten{1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                                     1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                                                     1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

// ---- step 2: Eisel-Lemire ---------------------------------------------------

struct Product128 final {
    std::uint64_t high{0U};
    std::uint64_t low{0U};
};

// The full product of two 64-bit numbers, in 32-bit halves (no compiler
// extension).
[[nodiscard]] Product128 multiply_64(const std::uint64_t left, const std::uint64_t right) noexcept {
    const std::uint64_t left_low = left & 0xFFFFFFFFU;
    const std::uint64_t left_high = left >> 32U;
    const std::uint64_t right_low = right & 0xFFFFFFFFU;
    const std::uint64_t right_high = right >> 32U;
    const std::uint64_t low_low = left_low * right_low;
    const std::uint64_t low_high = left_low * right_high;
    const std::uint64_t high_low = left_high * right_low;
    const std::uint64_t high_high = left_high * right_high;
    const std::uint64_t middle = (low_low >> 32U) + (low_high & 0xFFFFFFFFU) + (high_low & 0xFFFFFFFFU);
    Product128 product{};
    product.low = (middle << 32U) | (low_low & 0xFFFFFFFFU);
    product.high = high_high + (low_high >> 32U) + (high_low >> 32U) + (middle >> 32U);
    return product;
}

// A double's fields before its sign: the stored mantissa (52 bits) and the
// biased exponent (0x7FF for infinity).
struct BinaryFields final {
    std::uint64_t mantissa{0U};
    std::uint64_t biased_exponent{0U};

    [[nodiscard]] bool operator==(const BinaryFields& other) const noexcept {
        return mantissa == other.mantissa && biased_exponent == other.biased_exponent;
    }
    [[nodiscard]] bool operator!=(const BinaryFields& other) const noexcept {
        const bool equal = *this == other;
        return !equal;
    }
};

constexpr std::uint64_t infinite_exponent = 0x7FFU;

// w x 10^q rounded to a double (Lemire 2021, section 5, as fast_float's
// compute_float). Requirement: w != 0.
[[nodiscard]] BinaryFields eisel_lemire(const std::int64_t q, std::uint64_t w) noexcept {
    BinaryFields fields{};
    if (q < pow5_smallest_exponent) return fields;
    if (q > pow5_largest_exponent) {
        fields.biased_exponent = infinite_exponent;
        return fields;
    }
    const int leading = std::countl_zero(w);
    w <<= static_cast<unsigned int>(leading);
    const std::size_t row = static_cast<std::size_t>(q - pow5_smallest_exponent);
    Product128 product = multiply_64(w, pow5_table[row][0]);
    // 55 bits are needed (52 stored, the implicit one, a rounding bit and
    // one for the product's top); when the bits below them are all ones a
    // carry from the table's low word could change them.
    constexpr std::uint64_t precision_mask = 0xFFFFFFFFFFFFFFFFU >> 55U;
    if ((product.high & precision_mask) == precision_mask) {
        const Product128 second = multiply_64(w, pow5_table[row][1]);
        product.low += second.high;
        if (second.high > product.low) product.high += 1U;
    }
    const std::uint64_t upper_bit = product.high >> 63U;
    const unsigned int shift = static_cast<unsigned int>(upper_bit + 64U - 52U - 3U);
    std::uint64_t mantissa = product.high >> shift;
    // floor(q log2(10)) + 63 by the fixed-point 217706 / 2^16, exact over
    // the table's range.
    const std::int64_t power = ((217706 * q) >> 16) + 63;
    std::int64_t biased = power + static_cast<std::int64_t>(upper_bit) - leading + 1023;
    if (biased <= 0) {
        if (-biased + 1 >= 64) return fields;
        mantissa >>= static_cast<unsigned int>(-biased + 1);
        mantissa += mantissa & 1U;
        mantissa >>= 1U;
        fields.mantissa = mantissa & ((std::uint64_t{1} << 52U) - 1U);
        fields.biased_exponent = mantissa < (std::uint64_t{1} << 52U) ? 0U : 1U;
        return fields;
    }
    // An exact tie between two doubles can only come from these powers;
    // there the truncated product shows it, and rounding goes to even.
    if (product.low <= 1U && q >= -4 && q <= 23 && (mantissa & 3U) == 1U) {
        if ((mantissa << shift) == product.high) mantissa &= ~std::uint64_t{1};
    }
    mantissa += mantissa & 1U;
    mantissa >>= 1U;
    if (mantissa >= (std::uint64_t{2} << 52U)) {
        mantissa = std::uint64_t{1} << 52U;
        biased += 1;
    }
    mantissa &= ~(std::uint64_t{1} << 52U);
    if (biased >= static_cast<std::int64_t>(infinite_exponent)) {
        fields.biased_exponent = infinite_exponent;
        return fields;
    }
    fields.mantissa = mantissa;
    fields.biased_exponent = static_cast<std::uint64_t>(biased);
    return fields;
}

// ---- step 3: exact big integers ---------------------------------------------

// The most significant digits step 3 reads; the rest becomes one sticky
// digit (767 decide every double: Hough's bound, as fast_float's 768).
constexpr std::size_t big_digit_limit = 769U;
// Enough for 10^(769 + 324 + 1) times 2^53 with room (big_digit_limit's
// remarks in the header): 4096 bits.
constexpr std::size_t big_limb_capacity = 128U;

// An unsigned integer of 32-bit limbs, least significant first. Every
// operation keeps count minimal (no leading zero limb).
struct BigInteger final {
    std::array<std::uint32_t, big_limb_capacity> limbs{};
    std::size_t count{0U};
};

// The arithmetic is bounded by construction (the remark above); passing the
// capacity would be a defect in this file, so it ends the process.
void require_capacity(const std::size_t limbs) noexcept {
    if (limbs > big_limb_capacity) std::abort();
}

void multiply_add_small(BigInteger& value, const std::uint32_t factor, const std::uint32_t addend) noexcept {
    std::uint64_t carry = addend;
    for (std::size_t index = 0U; index < value.count; ++index) {
        const std::uint64_t product = static_cast<std::uint64_t>(value.limbs[index]) * factor + carry;
        value.limbs[index] = static_cast<std::uint32_t>(product);
        carry = product >> 32U;
    }
    if (carry != 0U) {
        require_capacity(value.count + 1U);
        value.limbs[value.count] = static_cast<std::uint32_t>(carry);
        value.count += 1U;
    }
}

void multiply_power_of_ten(BigInteger& value, std::int64_t exponent) noexcept {
    while (exponent >= 9) {
        multiply_add_small(value, 1000000000U, 0U);
        exponent -= 9;
    }
    std::uint32_t factor = 1U;
    while (exponent > 0) {
        factor *= 10U;
        exponent -= 1;
    }
    if (factor != 1U) multiply_add_small(value, factor, 0U);
}

void shift_left(BigInteger& value, const std::size_t bits) noexcept {
    if (value.count == 0U || bits == 0U) return;
    const std::size_t limb_shift = bits / 32U;
    const unsigned int bit_shift = static_cast<unsigned int>(bits % 32U);
    const std::size_t grown = value.count + limb_shift + 1U;
    require_capacity(grown);
    std::array<std::uint32_t, big_limb_capacity> shifted{};
    for (std::size_t index = 0U; index < value.count; ++index) {
        const std::uint64_t wide = static_cast<std::uint64_t>(value.limbs[index]) << bit_shift;
        shifted[index + limb_shift] |= static_cast<std::uint32_t>(wide);
        shifted[index + limb_shift + 1U] |= static_cast<std::uint32_t>(wide >> 32U);
    }
    value.limbs = shifted;
    value.count = grown;
    while (value.count != 0U && value.limbs[value.count - 1U] == 0U) value.count -= 1U;
}

void shift_right_one(BigInteger& value) noexcept {
    for (std::size_t index = 0U; index < value.count; ++index) {
        const std::uint32_t above = index + 1U < value.count ? value.limbs[index + 1U] : 0U;
        value.limbs[index] = (value.limbs[index] >> 1U) | (above << 31U);
    }
    while (value.count != 0U && value.limbs[value.count - 1U] == 0U) value.count -= 1U;
}

[[nodiscard]] std::size_t bit_length(const BigInteger& value) noexcept {
    if (value.count == 0U) return 0U;
    const std::uint32_t top = value.limbs[value.count - 1U];
    const std::size_t length = (value.count - 1U) * 32U + static_cast<std::size_t>(32 - std::countl_zero(top));
    return length;
}

// -1, 0 or 1 as left is below, equal to or above right.
[[nodiscard]] int compare(const BigInteger& left, const BigInteger& right) noexcept {
    if (left.count != right.count) return left.count < right.count ? -1 : 1;
    std::size_t index = left.count;
    while (index != 0U) {
        index -= 1U;
        if (left.limbs[index] != right.limbs[index]) return left.limbs[index] < right.limbs[index] ? -1 : 1;
    }
    return 0;
}

// left -= right. Requirement: left >= right.
void subtract(BigInteger& left, const BigInteger& right) noexcept {
    std::uint64_t borrow = 0U;
    for (std::size_t index = 0U; index < left.count; ++index) {
        const std::uint64_t taken = (index < right.count ? right.limbs[index] : 0U) + borrow;
        const std::uint64_t held = left.limbs[index];
        left.limbs[index] = static_cast<std::uint32_t>(held - taken);
        borrow = held < taken ? 1U : 0U;
    }
    while (left.count != 0U && left.limbs[left.count - 1U] == 0U) left.count -= 1U;
}

// The significant digits as an integer (at most big_digit_limit of them,
// the last one 1 when a nonzero digit was cut off), and the power of ten
// the cut adds.
struct BigDigits final {
    BigInteger digits{};
    std::int64_t added_exponent{0};
};

[[nodiscard]] BigDigits read_big_digits(const Decimal& decimal) noexcept {
    BigDigits read{};
    const std::size_t total = decimal.leading_zeros + decimal.significant;
    std::size_t taken = decimal.significant;
    bool sticky = false;
    if (taken > big_digit_limit) {
        for (std::size_t position = decimal.leading_zeros + big_digit_limit; position < total; ++position) {
            if (digit_at(decimal, position) != 0U) {
                sticky = true;
                break;
            }
        }
        read.added_exponent = static_cast<std::int64_t>(decimal.significant - big_digit_limit);
        taken = big_digit_limit;
    }
    std::uint32_t chunk = 0U;
    std::uint32_t chunk_scale = 1U;
    for (std::size_t position = decimal.leading_zeros; position < decimal.leading_zeros + taken; ++position) {
        chunk = chunk * 10U + digit_at(decimal, position);
        chunk_scale *= 10U;
        if (chunk_scale == 1000000000U) {
            multiply_add_small(read.digits, chunk_scale, chunk);
            chunk = 0U;
            chunk_scale = 1U;
        }
    }
    if (chunk_scale != 1U) multiply_add_small(read.digits, chunk_scale, chunk);
    if (sticky) {
        // One more digit, 1, standing for the nonzero rest: it moves the
        // value off any midpoint in the right direction.
        multiply_add_small(read.digits, 10U, 1U);
        read.added_exponent -= 1;
    }
    return read;
}

// Requirement: the value is nonzero and its decimal magnitude is within
// [10^-325, 10^311] (read_double checks before calling).
[[nodiscard]] std::optional<double> exact_big(const Decimal& decimal) noexcept {
    BigDigits read = read_big_digits(decimal);
    const std::int64_t exponent = decimal.exponent + read.added_exponent;
    BigInteger numerator = read.digits;
    BigInteger denominator{};
    denominator.limbs[0] = 1U;
    denominator.count = 1U;
    if (exponent >= 0) {
        multiply_power_of_ten(numerator, exponent);
    } else {
        multiply_power_of_ten(denominator, -exponent);
    }
    // Find s with 2^52 <= numerator 2^s / denominator < 2^53, s at most
    // 1074 (below that the double is subnormal and keeps fewer bits).
    // The estimate is the true s or one below it. An estimate at or above
    // 1074 is clamped before any shift, so no shift passes 1074 bits.
    std::int64_t scale = 52 - (static_cast<std::int64_t>(bit_length(numerator)) -
                               static_cast<std::int64_t>(bit_length(denominator)));
    BigInteger dividend{};
    BigInteger divisor{};
    const int attempts = scale >= 1074 ? 0 : 2;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        dividend = numerator;
        divisor = denominator;
        if (scale >= 0) {
            shift_left(dividend, static_cast<std::size_t>(scale));
        } else {
            shift_left(divisor, static_cast<std::size_t>(-scale));
        }
        BigInteger floor_bound = divisor;
        shift_left(floor_bound, 52U);
        if (attempt == 0 && compare(dividend, floor_bound) < 0) {
            scale += 1;
            continue;
        }
        break;
    }
    if (scale >= 1074) {
        scale = 1074;
        dividend = numerator;
        divisor = denominator;
        shift_left(dividend, 1074U);
    }
    // The quotient's bits, highest first: it is below 2^53, so 54 steps.
    BigInteger step_divisor = divisor;
    shift_left(step_divisor, 53U);
    std::uint64_t quotient = 0U;
    for (int bit = 53; bit >= 0; --bit) {
        if (compare(dividend, step_divisor) >= 0) {
            subtract(dividend, step_divisor);
            quotient |= std::uint64_t{1} << static_cast<unsigned int>(bit);
        }
        shift_right_one(step_divisor);
    }
    // Round half to even: the remainder against half the divisor.
    BigInteger twice_remainder = dividend;
    shift_left(twice_remainder, 1U);
    const int against_half = compare(twice_remainder, divisor);
    if (against_half > 0 || (against_half == 0 && (quotient & 1U) != 0U)) quotient += 1U;
    if (quotient == (std::uint64_t{1} << 53U)) {
        quotient >>= 1U;
        scale -= 1;
    }
    // quotient x 2^-scale is below 2^53 x 2^971 = 2^1024 exactly when
    // -scale <= 971.
    if (-scale > 971) return std::nullopt;
    const double magnitude = std::ldexp(static_cast<double>(quotient), static_cast<int>(-scale));
    const double value = decimal.negative ? -magnitude : magnitude;
    return value;
}

} // namespace

std::optional<std::int64_t> read_signed(const std::string_view text) noexcept {
    std::size_t at = 0U;
    const bool negative = !text.empty() && text[0] == '-';
    if (negative) at = 1U;
    if (at == text.size()) return std::nullopt;
    // The magnitude, held unsigned: INT64_MIN's magnitude is 2^63.
    const std::uint64_t limit = negative ? (std::uint64_t{1} << 63U) : (std::uint64_t{1} << 63U) - 1U;
    std::uint64_t magnitude = 0U;
    while (at < text.size()) {
        const char character = text[at];
        if (!decimal_digit(character)) return std::nullopt;
        const std::uint64_t digit = static_cast<std::uint64_t>(character - '0');
        if (magnitude > (limit - digit) / 10U) return std::nullopt;
        magnitude = magnitude * 10U + digit;
        at += 1U;
    }
    if (!negative) return static_cast<std::int64_t>(magnitude);
    if (magnitude == (std::uint64_t{1} << 63U)) return INT64_MIN;
    return -static_cast<std::int64_t>(magnitude);
}

std::optional<std::uint64_t> read_unsigned(const std::string_view text) noexcept {
    std::size_t at = 0U;
    const bool negative = !text.empty() && text[0] == '-';
    if (negative) at = 1U;
    if (at == text.size()) return std::nullopt;
    std::uint64_t magnitude = 0U;
    while (at < text.size()) {
        const char character = text[at];
        if (!decimal_digit(character)) return std::nullopt;
        const std::uint64_t digit = static_cast<std::uint64_t>(character - '0');
        if (magnitude > (UINT64_MAX - digit) / 10U) return std::nullopt;
        magnitude = magnitude * 10U + digit;
        at += 1U;
    }
    // "-0" is zero; any other negative number does not fit.
    if (negative && magnitude != 0U) return std::nullopt;
    return magnitude;
}

std::optional<double> read_double(const std::string_view text) noexcept {
    const Decimal decimal = split(text);
    if (decimal.significant == 0U) {
        const double zero = decimal.negative ? -0.0 : 0.0;
        return zero;
    }
    // The value lies in [10^(magnitude - 1), 10^magnitude).
    const std::int64_t magnitude = static_cast<std::int64_t>(decimal.significant) + decimal.exponent;
    if (magnitude > 310) return std::nullopt;
    if (magnitude < -324) {
        const double zero = decimal.negative ? -0.0 : 0.0;
        return zero;
    }
    const std::size_t taken = decimal.significant < 19U ? decimal.significant : 19U;
    std::uint64_t w = 0U;
    for (std::size_t position = decimal.leading_zeros; position < decimal.leading_zeros + taken; ++position) {
        w = w * 10U + digit_at(decimal, position);
    }
    const std::int64_t q = decimal.exponent + static_cast<std::int64_t>(decimal.significant - taken);
    const bool cut = decimal.significant > 19U;

    if (!cut && w <= (std::uint64_t{1} << 53U) && q >= -22 && q <= 22) {
        const double significand = static_cast<double>(w);
        const double power = exact_powers_of_ten[static_cast<std::size_t>(q < 0 ? -q : q)];
        const double magnitude_value = q < 0 ? significand / power : significand * power;
        const double value = decimal.negative ? -magnitude_value : magnitude_value;
        return value;
    }

    const BinaryFields fields = eisel_lemire(q, w);
    bool decided = true;
    if (cut) {
        const BinaryFields above = eisel_lemire(q, w + 1U);
        decided = fields == above;
    }
    if (decided) {
        if (fields.biased_exponent == infinite_exponent) return std::nullopt;
        const double value = assemble(fields.mantissa, fields.biased_exponent, decimal.negative);
        return value;
    }
    const std::optional<double> value = exact_big(decimal);
    return value;
}

} // namespace stx_json::detail
