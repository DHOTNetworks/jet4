#include "jet4/datetime.h"

#include <cmath>
#include <cstdio>
#include <limits>

namespace jet4 {

std::int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

void civil_from_days(std::int64_t z, int& y, unsigned& m, unsigned& d) {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int>(yoe) + static_cast<int>(era) * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
}

std::string format_ole_datetime(double ole) {
    if (!std::isfinite(ole)) return {};
    const std::int64_t base = days_from_civil(OLE_BASE_YEAR, OLE_BASE_MONTH, OLE_BASE_DAY);
    std::int64_t whole = static_cast<std::int64_t>(std::floor(ole));
    double frac = ole - static_cast<double>(whole);
    long long msec = static_cast<long long>(std::llround(frac * 86400000.0));
    if (msec >= 86400000) {
        msec = 0;
        ++whole;
    }
    if (msec < 0) msec = 0;
    int y = 0;
    unsigned mo = 0, d = 0;
    civil_from_days(base + whole, y, mo, d);
    if (y < 1 || y > 9999) return {};
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02uT%02lld:%02lld:%02lld.%03lld",
                  y, mo, d,
                  msec / 3600000,
                  (msec / 60000) % 60,
                  (msec / 1000) % 60,
                  msec % 1000);
    return buf;
}

std::string format_ext_datetime(const ExtDateTime& value) {
    std::int64_t days = value.days + static_cast<std::int64_t>(value.seconds / 86400u);
    std::uint32_t seconds = value.seconds % 86400u;
    std::uint32_t nanos = value.nanos;
    days += static_cast<std::int64_t>(nanos / 1000000000u);
    nanos %= 1000000000u;

    const std::int64_t epoch = days_from_civil(1, 1, 1);
    int y = 0;
    unsigned mo = 0, d = 0;
    civil_from_days(epoch + days, y, mo, d);
    if (y < 1 || y > 9999) return {};
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02uT%02u:%02u:%02u.%03u",
                  y, mo, d,
                  seconds / 3600u,
                  (seconds / 60u) % 60u,
                  seconds % 60u,
                  nanos / 1000000u);
    return buf;
}

bool decode_ext_datetime(const std::uint8_t* data, std::size_t len,
                         ExtDateTime& out) {
    if (data == nullptr || len < 42) return false;
    auto read_digits = [&](std::size_t offset, int count, std::uint64_t& value) -> bool {
        std::uint64_t v = 0;
        for (int i = 0; i < count; ++i) {
            const std::uint8_t c = data[offset + static_cast<std::size_t>(i)];
            if (c < '0' || c > '9') return false;
            if (v > (std::numeric_limits<std::uint64_t>::max() - 9u) / 10u) return false;
            v = v * 10u + static_cast<std::uint64_t>(c - '0');
        }
        value = v;
        return true;
    };

    std::uint64_t days = 0, seconds = 0, fraction = 0;
    if (!read_digits(0, 19, days)) return false;
    if (data[19] != ':') return false;
    if (!read_digits(20, 12, seconds)) return false;
    if (!read_digits(32, 7, fraction)) return false;
    if (data[39] != ':' || data[40] != '7' || data[41] != 0x00) return false;
    if (days > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return false;
    }
    if (seconds > std::numeric_limits<std::uint32_t>::max()) return false;
    if (fraction > 9999999u) return false;

    out.days = static_cast<std::int64_t>(days);
    out.seconds = static_cast<std::uint32_t>(seconds);
    out.nanos = static_cast<std::uint32_t>(fraction * 100u);
    return true;
}

bool encode_ext_datetime(const ExtDateTime& value,
                         std::array<std::uint8_t, 42>& out) {
    if (value.days < 0) return false;
    auto write_digits = [&](std::size_t offset, int count, std::uint64_t number) {
        for (int i = count - 1; i >= 0; --i) {
            out[offset + static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>('0' + (number % 10u));
            number /= 10u;
        }
    };
    std::uint64_t days = static_cast<std::uint64_t>(value.days);
    if (days > 9999999999999999999ull) return false;
    if (value.nanos > 999999999u) return false;
    write_digits(0, 19, days);
    out[19] = ':';
    write_digits(20, 12, value.seconds);
    write_digits(32, 7, value.nanos / 100u);
    out[39] = ':';
    out[40] = '7';
    out[41] = 0x00;
    return true;
}

bool ole_to_ext_datetime(double ole, ExtDateTime& out) {
    if (!std::isfinite(ole)) return false;
    const std::int64_t ole_base = days_from_civil(OLE_BASE_YEAR, OLE_BASE_MONTH, OLE_BASE_DAY);
    const std::int64_t ext_base = days_from_civil(1, 1, 1);
    std::int64_t days = static_cast<std::int64_t>(std::floor(ole));
    double fraction = ole - static_cast<double>(days);
    if (fraction < 0.0) fraction = 0.0;
    long double nanos_ld = static_cast<long double>(fraction) * 86400000000000.0L;
    std::uint64_t nanos = static_cast<std::uint64_t>(std::llround(nanos_ld));
    std::uint64_t seconds = nanos / 1000000000ull;
    nanos %= 1000000000ull;
    if (seconds >= 86400ull) {
        ++days;
        seconds -= 86400ull;
    }
    ExtDateTime value;
    value.days = days - ext_base + ole_base;
    value.seconds = static_cast<std::uint32_t>(seconds);
    value.nanos = static_cast<std::uint32_t>(nanos);
    out = value;
    return true;
}

bool ext_datetime_to_ole(const ExtDateTime& value, double& out) {
    const std::int64_t ole_base = days_from_civil(OLE_BASE_YEAR, OLE_BASE_MONTH, OLE_BASE_DAY);
    const std::int64_t ext_base = days_from_civil(1, 1, 1);
    long double days = static_cast<long double>(value.days + ext_base - ole_base);
    long double fraction = (static_cast<long double>(value.seconds) * 1000000000.0L +
                            static_cast<long double>(value.nanos)) / 86400000000000.0L;
    out = static_cast<double>(days + fraction);
    return true;
}

} // namespace jet4
