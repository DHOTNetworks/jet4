#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "jet4/status.h"
#include "jet4/bytes.h"
#include "jet4/types.h"
#include "jet4/tdef.h"
#include "jet4/page.h"

namespace jet4 {

struct Row {
    std::uint32_t page_number = 0;
    std::uint16_t slot_index = 0;
    bool deleted = false;      // set only when a scan includes deleted slots
    std::vector<Value> values; // indexed by logical column (0..max_columns-1)
};

// A long-value (memo/OLE) page referenced by a row.  Used when deleting rows
// so the engine can return those pages to the table's LVAL usage maps instead
// of leaving orphaned pages behind until compaction.
struct LvalPage {
    std::uint16_t column_number = 0;
    std::uint32_t page = 0;
    std::uint8_t row = 0;
};

// Row decode policy.  The defaults mirror Jackcess TableImpl:
//   * 0x8000 marks a deleted row (never decoded for normal scans),
//   * 0x4000 marks an overflow pointer whose target is followed,
//   * overflow targets are themselves marked deleted and that bit is ignored,
//   * the chain is hop-capped so a corrupt cycle cannot spin.
struct DecodeOptions {
    bool ignore_deleted = false;
    bool follow_overflow = true;
    std::size_t max_overflow_hops = 8;
    std::vector<LvalPage>* lval_pages = nullptr;
    // Optional out-parameter: number of overflow hops that were followed.
    std::size_t* overflow_hops = nullptr;
    // Optional out-parameter: one entry per decoded long value (Phase 5).
    std::vector<struct LvalValueInfo>* lval_values = nullptr;
    // Optional column projection (Phase 9): when non-null, only columns
    // whose mask entry (indexed by column_number) is set are decoded;
    // others stay null.  Long values of unrequested columns are not read.
    const std::vector<char>* project_mask = nullptr;
};

// Per-long-value decode classification (Phase 5 audit).  `kind` follows
// Jackcess LongValueColumnImpl type flags: 0=inline on this page (0x80),
// 1=single other page (0x40), 2=chained other pages (0x00).
struct LvalValueInfo {
    std::uint16_t column_number = 0;
    std::uint8_t kind = 0;
    std::uint32_t length = 0;
    std::uint32_t first_page = 0;
    std::uint8_t first_row = 0;
};

// Encode-side reporting (Phase 5): rows appended to pre-existing LVAL
// pages while packing, so a failed insert can undo them exactly.
struct EncodeOptions {
    struct PackedLval {
        std::uint16_t column_number = 0;
        std::uint32_t page = 0;
        std::uint16_t row = 0;
    };
    std::vector<PackedLval>* packed_lvals = nullptr;
    // Every newly allocated long-value page (reused-free-pool pages are
    // below the EOF-at-encode-start watermark, so callers must not infer
    // them from a [before, size) range scan).
    struct AllocatedLval {
        std::uint16_t column_number = 0;
        std::uint32_t page = 0;
    };
    std::vector<AllocatedLval>* allocated_lvals = nullptr;
};

class RowCodec {
public:
    static Result<Row> decode(const TableDef& table, const Page& page, std::uint16_t slot_index,
        const std::function<Page(std::uint32_t)>& read_page, bool ignore_deleted = false,
        std::vector<LvalPage>* lval_pages = nullptr);
    static Result<Row> decode(const TableDef& table, const Page& page, std::uint16_t slot_index,
        const std::function<Page(std::uint32_t)>& read_page, const DecodeOptions& options);
    static Result<Bytes> encode(const TableDef& table, const std::vector<Value>& values);
    static Result<Bytes> encode(const TableDef& table, const std::vector<Value>& values, std::vector<Page>& pages);
    static Result<Bytes> encode(const TableDef& table, const std::vector<Value>& values,
                                std::vector<Page>& pages, EncodeOptions& options);
};

} // namespace jet4