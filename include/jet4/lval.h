#pragma once
#include <cstdint>
#include "jet4/status.h"
#include "jet4/table.h"

namespace jet4 {

// Long-value (MEMO/OLE) audit (Phase 5).
//
// Walks every live row, classifying each non-null long value as inline /
// single-page / chained (Jackcess LongValueColumnImpl type flags), and
// cross-checks page ownership against the per-column LVAL usage maps:
//   values               non-null long values in live rows
//   inline_values        stored on the row page itself (0x80)
//   single_page_values   one other page (0x40)
//   chained_values       fragment chains (0x00)
//   referenced_pages     distinct LVAL pages referenced by live rows
//   owned_pages          distinct pages in the columns' owned maps
//   missing_owned        referenced pages absent from their column's owned
//                        map (integrity failure)
//   unreferenced_owned   owned pages no live row references.  Access defers
//                        reclamation to compaction, so on Access-authored
//                        files these are deleted-but-not-yet-compacted
//                        pages, reported for visibility; engine delete /
//                        update / clear release single-row pages eagerly
//                        and never leave owned-unreferenced pages behind
//                        for values it wrote itself.
//   owned_free_pages     subset of unreferenced_owned also marked in the
//                        column free-space map
//   decode_errors        rows the scan could not decode (see ScanReport)
// ok() requires no missing ownership and no decode errors.
struct LvalAuditReport {
    std::uint64_t values = 0, inline_values = 0, single_page_values = 0;
    std::uint64_t chained_values = 0, referenced_pages = 0, owned_pages = 0;
    std::uint64_t missing_owned = 0, unreferenced_owned = 0;
    std::uint64_t owned_free_pages = 0, decode_errors = 0;
    bool ok() const { return missing_owned == 0 && decode_errors == 0; }
};

Result<LvalAuditReport> audit_long_values(const Table& table,
                                          const ScanOptions& options = {});

} // namespace jet4
