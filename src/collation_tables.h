#pragma once

namespace jet4 {
namespace collation_tables {

// Raw Jackcess collation resource tables.  Each string is LF-terminated text
// with no trailing newline; surrogate code points are absent from the ext
// tables (see collation_data.cpp for how they are reconstructed).
extern const char* const GENLEG_CODES;
extern const char* const GENLEG_EXT_CODES;
extern const char* const GEN_CODES;
extern const char* const GEN_EXT_CODES;
extern const char* const GEN97_CODES;
extern const char* const GEN97_MAPPINGS;

} // namespace collation_tables
} // namespace jet4
