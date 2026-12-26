#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jet4/status.h"

namespace jet4 {

/// The three Jet 4 text collations Jackcess implements.  All three use the
/// General sort order value (1033) and differ only in the version byte.
enum class CollationKind {
    GeneralLegacy, // (1033,  0) Access 2000-2007
    General,       // (1033,  1) Access 2010+
    General97,     // (1033, -1) Access 97
};

/// Resolve a TDEF sort order + version pair to a supported collation.
/// Any other sort order (for example Simple or Unicode) yields
/// ErrorCode::UnsupportedSortOrder; jet4 refuses to guess at a weight table
/// it does not have.
Result<CollationKind> collation_kind(std::uint16_t sort_order,
                                     std::int8_t version);

/// Human-readable name for diagnostics.
const char* collation_name(CollationKind kind);

/// Encode a UTF-8 text value into the index key body for the given collation
/// (without the leading per-column start/null flag).  `ascending` selects the
/// descending byte-inversion rules.
Result<std::vector<std::uint8_t>> encode_text_key(const std::string& utf8,
                                                  bool ascending,
                                                  CollationKind kind);

} // namespace jet4
