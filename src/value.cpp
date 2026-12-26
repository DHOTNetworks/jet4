#include "jet4/types.h"

#include <algorithm>
#include <string>

namespace jet4 {

namespace {

std::string magnitude_digits(const Numeric& value) {
    std::array<std::uint8_t, 16> mag = value.magnitude;
    std::string digits;
    digits.reserve(40);
    while (true) {
        unsigned remainder = 0;
        bool nonzero = false;
        for (std::size_t i = 0; i < mag.size(); ++i) {
            unsigned current = remainder * 256u + mag[i];
            mag[i] = static_cast<std::uint8_t>(current / 10u);
            remainder = current % 10u;
            if (mag[i] != 0) nonzero = true;
        }
        digits.push_back(static_cast<char>('0' + remainder));
        if (!nonzero) break;
    }
    std::reverse(digits.begin(), digits.end());
    // Strip leading zeroes, but keep one digit for the value zero.
    std::size_t first = digits.find_first_not_of('0');
    if (first == std::string::npos) return "0";
    return digits.substr(first);
}

// Unscaled digit string normalised to an integer (no leading zeroes), used by
// the comparison helpers.
std::string scaled_digits(const Numeric& value, int scale) {
    std::string digits = magnitude_digits(value);
    if (digits == "0") return digits;
    if (scale > value.scale) {
        digits.append(static_cast<std::size_t>(scale - value.scale), '0');
    }
    return digits;
}

int compare_unsigned_digits(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    int cmp = a.compare(b);
    if (cmp < 0) return -1;
    if (cmp > 0) return 1;
    return 0;
}

} // namespace

std::string money_decimal(const Money& value) {
    const bool negative = value.scaled < 0;
    std::uint64_t magnitude = negative
        ? static_cast<std::uint64_t>(-(value.scaled + 1)) + 1
        : static_cast<std::uint64_t>(value.scaled);
    const std::uint64_t whole = magnitude / 10000u;
    const std::uint64_t fraction = magnitude % 10000u;
    std::string out;
    if (negative) out.push_back('-');
    out += std::to_string(whole);
    out.push_back('.');
    std::string frac = std::to_string(fraction);
    if (frac.size() < 4) out.append(4 - frac.size(), '0');
    out += frac;
    return out;
}

std::string numeric_decimal(const Numeric& value) {
    if (value.is_zero()) {
        // BigDecimal preserves the scale, including for zero.
        if (value.scale <= 0) return "0";
        std::string out = "0.";
        out.append(static_cast<std::size_t>(value.scale), '0');
        return out;
    }

    std::string digits = magnitude_digits(value);
    if (value.scale > 0) {
        std::size_t scale = static_cast<std::size_t>(value.scale);
        if (digits.size() <= scale) {
            digits.insert(0, scale - digits.size() + 1, '0');
        }
        digits.insert(digits.size() - scale, 1, '.');
    } else if (value.scale < 0) {
        digits.append(static_cast<std::size_t>(-value.scale), '0');
    }
    if (value.negative) digits.insert(digits.begin(), '-');
    return digits;
}

bool numeric_equal(const Numeric& a, const Numeric& b) {
    return numeric_compare(a, b) == 0;
}

int numeric_compare(const Numeric& a, const Numeric& b) {
    const bool a_zero = a.is_zero();
    const bool b_zero = b.is_zero();
    if (a_zero && b_zero) return 0;
    if (a_zero) return b.negative ? 1 : -1;
    if (b_zero) return a.negative ? -1 : 1;

    const bool a_neg = a.negative;
    const bool b_neg = b.negative;
    if (a_neg != b_neg) return a_neg ? -1 : 1;

    const int scale = std::max<int>(a.scale, b.scale);
    const std::string ad = scaled_digits(a, scale);
    const std::string bd = scaled_digits(b, scale);
    int cmp = compare_unsigned_digits(ad, bd);
    return a_neg ? -cmp : cmp;
}

} // namespace jet4
