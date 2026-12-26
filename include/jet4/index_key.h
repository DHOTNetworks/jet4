#pragma once
#include <cstdint>
#include <vector>
#include "jet4/status.h"
#include "jet4/tdef.h"
#include "jet4/types.h"

namespace jet4 {

// Encode one index key (without per-column start flag handling beyond the
// flag bytes emitted here) for the given index and row values.
Result<std::vector<std::uint8_t>> encode_index_key(const TableDef& table,
                                                  const IndexDef& index,
                                                  const std::vector<Value>& values);

// Encode a prefix search key: the first `prefix_count` index columns take
// their values from `values` (column-number addressed, exactly like
// encode_index_key); each remaining column emits the single ascending
// null-flag byte 0x00.  This mirrors Jackcess
// constructPartialIndexRowFromEntry(MIN_VALUE) + createEntryBytes, whose
// result is a lower bound for every entry sharing the provided prefix, in
// both ascending and descending columns.
Result<std::vector<std::uint8_t>> encode_index_key_prefix(
    const TableDef& table, const IndexDef& index,
    const std::vector<Value>& values, std::size_t prefix_count);

// True when every index column is null (BOOLEAN columns are never null).
// Jackcess calls this a "null entry": ignore-nulls indexes skip it, and
// unique indexes do not treat two null entries as duplicates.
bool index_entry_is_null(const TableDef& table, const IndexDef& index,
                         const std::vector<Value>& values);

} // namespace jet4