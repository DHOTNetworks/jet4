#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include <variant>
#include <optional>

namespace jet4 {

enum class DataType : std::uint8_t {
    Boolean = 0x01,
    Byte = 0x02,
    Int = 0x03,
    Long = 0x04,
    Money = 0x05,
    Float = 0x06,
    Double = 0x07,
    ShortDateTime = 0x08,
    Binary = 0x09,
    Text = 0x0A,
    Ole = 0x0B,
    Memo = 0x0C,
    Guid = 0x0F,
    Numeric = 0x10,
    BigBinary = 0x11,
    ComplexType = 0x12,
    BigInt = 0x13,
    ExtDateTime = 0x14,
};

struct Guid { std::uint8_t b[16]{}; };

/// OLE automation date (days since 1899-12-30).  Used by SHORT_DATE_TIME.
struct DateTime { double ole = 0.0; };

/// Jet MONEY is a signed 64-bit integer scaled by 10^4.  Keeping it as a
/// distinct type prevents money and BIG_INT values from being conflated.
struct Money {
    static constexpr int scale = 4;
    std::int64_t scaled = 0;
};

/// Jet NUMERIC (0x10): one sign byte plus a 16-byte unsigned magnitude whose
/// four 4-byte groups are stored little-endian in the file.  `magnitude` is
/// kept in canonical big-endian order so round trips are byte-exact and no
/// precision is lost.  `scale` is the column scale (number of decimal digits).
struct Numeric {
    bool negative = false;
    std::array<std::uint8_t, 16> magnitude{}; // big-endian
    std::int8_t scale = 0;

    bool is_zero() const {
        for (std::uint8_t b : magnitude) {
            if (b != 0) return false;
        }
        return true;
    }
};

/// Jet EXT_DATE_TIME (0x14): the value is stored as three ASCII fields, which
/// represent a civil date/time independent of any OLE floating-point date.
/// Keeping the fields instead of a double preserves nanosecond fractions and
/// the full year 0001..9999 range exactly.
struct ExtDateTime {
    std::int64_t days = 0;      // days since 0001-01-01
    std::uint32_t seconds = 0;  // seconds since midnight (0..86399)
    std::uint32_t nanos = 0;    // nanoseconds, multiple of 100
};

using Value = std::variant<
    std::monostate, // null
    bool,
    std::uint8_t,
    std::int16_t,
    std::int32_t,
    std::int64_t, // BIG_INT
    Money,
    Numeric,
    float,
    double,
    std::vector<std::uint8_t>, // binary
    std::string, // text
    Guid,
    DateTime,
    ExtDateTime
>;

/// Canonical, locale-independent decimal rendering used by dumps and tests.
/// Money always renders with exactly four fractional digits.
std::string money_decimal(const Money& value);

/// Canonical BigDecimal-compatible rendering of a numeric value (plain string,
/// no exponent).  Negative zero renders as "0".
std::string numeric_decimal(const Numeric& value);

/// True when two numeric values compare equal after aligning scales.
bool numeric_equal(const Numeric& a, const Numeric& b);

/// Three-way numeric comparison (negative < zero < positive), aligning scales.
int numeric_compare(const Numeric& a, const Numeric& b);

} // namespace jet4
