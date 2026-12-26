#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "jet4/row.h"
#include "jet4/status.h"
#include "jet4/page.h"
#include "jet4/table.h"

namespace jet4 {

struct IndexPageInfo {
    std::uint8_t type = 0;
    std::uint8_t level = 0;
    std::uint16_t prefix_len = 0;
    std::uint16_t free_space = 0;
    std::uint32_t tdef_page = 0;
    std::uint32_t write_stamp = 0;
    std::uint32_t prev_page = 0;
    std::uint32_t next_page = 0;
    std::uint32_t child_tail_page = 0;
    std::uint32_t entry_count = 0;
    std::uint32_t total_compressed_bytes = 0;
    std::vector<std::uint32_t> child_pages; // node only
};

// Parse a single index page header + entry mask. Does not follow children.
Result<IndexPageInfo> parse_index_page(const Page& page);

// Recursively count leaf entries rooted at root_page.
Result<std::uint64_t> count_index_entries(
    std::uint32_t root_page,
    const std::function<Page(std::uint32_t)>& read_page,
    std::uint32_t tdef_page);

// Collect leaf entry (page,row) pairs.
Result<std::vector<std::pair<std::uint32_t,std::uint8_t>>> collect_index_leaf_rowids(
    std::uint32_t root_page,
    const std::function<Page(std::uint32_t)>& read_page,
    std::uint32_t tdef_page);

// A leaf index entry: the fully reconstructed key bytes plus the data row it
// points at.  Used by audits/tests that need to compare stored keys against
// keys recomputed from row values.
struct IndexEntry {
    std::vector<std::uint8_t> key;
    std::uint32_t data_page = 0;
    std::uint8_t data_row = 0;
};

Result<std::vector<IndexEntry>> collect_index_entries(
    std::uint32_t root_page,
    const std::function<Page(std::uint32_t)>& read_page,
    std::uint32_t tdef_page);

// Rebuild an index bottom-up from the given rows. Returns the new root page.
// Allocated pages are appended to `pages` and marked in `idx.owned_*` by the
// caller? This function sets idx.root_page and idx.owned_row/page.
Result<std::uint32_t> rebuild_index(TableDef& table, IndexDef& idx,
                                   const std::vector<Row>& rows,
                                   std::vector<Page>& pages);


// Insert one entry.  `unique` rejects a duplicate key (anywhere in the
// tree, including across a leaf boundary) unless `is_null_entry` (every
// index column null) — Jackcess allows multiple all-null entries even in a
// unique index.  `ignore_nulls && is_null_entry` inserts nothing at all.
// On success idx.unique_entry_count is incremented iff the key is new.
Result<void> index_insert_entry(TableDef& table, IndexDef& idx,
                                std::vector<Page>& pages,
                                const std::vector<std::uint8_t>& key,
                                std::uint32_t data_page, std::uint8_t data_row,
                                bool unique, bool ignore_nulls,
                                bool is_null_entry);

Result<void> index_delete_entry(TableDef& table, IndexDef& idx,
                               std::vector<Page>& pages,
                               const std::vector<std::uint8_t>& key,
                               std::uint32_t data_page, std::uint8_t data_row);

// ---------------------------------------------------------------------------
// Index cursor (Phase 4)
//
// Snapshot cursor over one index: the ordered (key,rowid) entries are
// collected at open (tree must be strictly sorted or open fails).  Writes
// after open are not visible.  next()/prev() move in index order and skip
// entries whose row is missing or deleted.  Search keys are supplied in
// INDEX-column order and may be a prefix (partial key): a prefix matches
// every entry sharing the encoded prefix, mirroring Jackcess
// constructPartialIndexRowFromEntry(MIN_VALUE) semantics.
// ---------------------------------------------------------------------------

class IndexCursor {
public:
    IndexCursor() = default;

    static Result<IndexCursor> open(Table table, const IndexDef& index);
    static Result<IndexCursor> open(Table table, const std::string& index_name);
    // Range-open: start/end are prefix-or-full keys in index-column order;
    // std::nullopt means unbounded on that side.
    static Result<IndexCursor> open_range(
        Table table, const IndexDef& index,
        const std::optional<std::vector<Value>>& start, bool start_inclusive,
        const std::optional<std::vector<Value>>& end, bool end_inclusive);

    // Advance/retreat one live entry.  Returns false at the bound.
    Result<bool> next(Row& out);
    Result<bool> prev(Row& out);
    void reset_forward();
    void reset_backward();

    // Seek to the first entry matching the prefix (within this cursor's
    // range); on success `out` is that row and the cursor sits just past
    // it (prev() returns it again).  On failure the position is unchanged.
    Result<bool> find_first(const std::vector<Value>& prefix_values, Row& out);

    const IndexDef& index() const { return index_; }
    const Table& table() const { return table_; }
    std::size_t size() const { return hi_ > lo_ ? hi_ - lo_ : 0; }
    std::size_t skipped() const { return skipped_; }

private:
    Result<bool> decode_entry(const IndexEntry& entry, Row& out) const;
    Table table_{};
    IndexDef index_{};
    std::vector<IndexEntry> entries_;
    std::size_t lo_ = 0, hi_ = 0; // [lo_, hi_) window into entries_
    std::size_t pos_ = 0;         // next forward index
    std::size_t skipped_ = 0;
};

// ---------------------------------------------------------------------------
// Index audit (Phase 4)
//
// Recomputes every entry key from its row and compares the walked entry
// multiset against the expected multiset derived from live rows:
//   entries         walked leaf entries
//   expected        live rows that should be indexed (ignore-nulls excluded)
//   missing         expected (key,rowid) pairs not present in the tree
//   dangling        walked entries pointing at non-live rows
//   order_violations non-strictly-increasing adjacent (key,rowid) pairs
//   key_mismatches  entries whose stored bytes != recomputed bytes
//   duplicate_violations equal keys in a unique index (all-null excluded)
//   encode_errors   live rows whose key could not be encoded
// stored/computed unique counts are idx.unique_entry_count vs the number
// of distinct walked key byte strings.
// ---------------------------------------------------------------------------
struct IndexAuditReport {
    std::uint64_t entries = 0, expected = 0, missing = 0, dangling = 0;
    std::uint64_t order_violations = 0, key_mismatches = 0;
    std::uint64_t duplicate_violations = 0, encode_errors = 0;
    std::uint32_t stored_unique_count = 0, computed_unique_count = 0;
    // Note: stored vs computed unique counts are reported but do NOT affect
    // ok().  Access itself leaves that counter stale after updates/deletes
    // (verified on Data.002: 20 indexes drift in both directions while every
    // entry is structurally perfect), and Jackcess tolerates it.  Our
    // rebuild_index() recomputes the exact value, healing any drift.
    bool ok() const {
        return missing == 0 && dangling == 0 && order_violations == 0 &&
               key_mismatches == 0 && duplicate_violations == 0 &&
               encode_errors == 0;
    }
};

Result<IndexAuditReport> audit_index(const Table& table, const IndexDef& index,
                                     const ScanOptions& options);

} // namespace jet4
