#pragma once
#include <array>
#include <cstdint>
#include <string>
#include "jet4/types.h"

namespace jet4 {

/// Number of days from the civil epoch 1970-01-01 to the given civil date.
std::int64_t days_from_civil(int year, unsigned month, unsigned day);

/// Inverse of days_from_civil().
void civil_from_days(std::int64_t days, int& year, unsigned& month, unsigned& day);

/// OLE automation date base is 1899-12-30.
constexpr int OLE_BASE_YEAR = 1899;
constexpr unsigned OLE_BASE_MONTH = 12;
constexpr unsigned OLE_BASE_DAY = 30;

/// Render an OLE automation date as yyyy-MM-ddTHH:mm:ss.SSS.  Never uses the
/// host locale or timezone.  Returns an empty string for non-finite values or
/// dates outside years 0001..9999.
std::string format_ole_datetime(double ole);

/// Render a Jet EXT_DATE_TIME value as yyyy-MM-ddTHH:mm:ss.SSS.
std::string format_ext_datetime(const ExtDateTime& value);

/// Decode the 42-byte Jet EXT_DATE_TIME representation.  Returns false (and
/// leaves `out` untouched) when the field is malformed.
bool decode_ext_datetime(const std::uint8_t* data, std::size_t len,
                         ExtDateTime& out);

/// Encode a Jet EXT_DATE_TIME value into its 42-byte representation.
/// Returns false when the value cannot be represented.
bool encode_ext_datetime(const ExtDateTime& value,
                         std::array<std::uint8_t, 42>& out);

/// Convert between an OLE automation date and a Jet EXT_DATE_TIME value.
/// These conversions are lossy (the OLE date is a binary double), but keep
/// the civil date and sub-second fraction where representable.
bool ole_to_ext_datetime(double ole, ExtDateTime& out);
bool ext_datetime_to_ole(const ExtDateTime& value, double& out);

} // namespace jet4
