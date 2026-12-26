#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "jet4/schema.h"
#include "jet4/status.h"
#include "jet4/tdef.h"
#include "jet4/page.h"
#include "jet4/row.h"
#include "jet4/usage_map.h"

namespace jet4 {

struct RowId {
    std::uint32_t page = 0;
    std::uint16_t row = 0;
};

// Read policy for Table::scan / TableCursor.
//
// Defaults match Jackcess TableImpl: live rows only, overflow chains followed,
// stale usage maps salvaged.  Deleted-row access is diagnostic-only (legacy
// name recovery); never use it for counts or balances.
struct ScanOptions {
    bool include_deleted = false;
    bool salvage_stale_maps = true;
    bool follow_overflow_chains = true;
    std::size_t max_overflow_hops = 8;
    bool include_lval_refs = false;
    bool include_lval_values = false;
    // Column projection (Phase 9): column_numbers to decode; empty = all.
    // Unrequested columns stay null and their long values are not read.
    std::vector<std::uint16_t> projection;
};

// Per-scan diagnostics.  Every slot falls into exactly one of
// live/deleted/empty/invalid/decode-failed, so the counters can be used to
// prove that nothing was dropped silently.
struct ScanReport {
    std::size_t live_rows = 0, deleted_rows = 0;
    std::size_t overflow_followed = 0, overflow_broken = 0;
    std::size_t invalid_slots = 0, empty_slots = 0, decode_failed = 0;
    // Decode failures on LIVE rows only (decode_failed also counts deleted
    // rows, whose partially overwritten content may legitimately not decode).
    std::size_t live_decode_failed = 0;
    std::size_t owner_mismatch = 0, salvage_pages = 0;
    std::optional<Status> first_error;

    void note_error(const Status& st) {
        if (!first_error) first_error = st;
    }
};

// Lightweight per-row view.  Reads by column number or name without building
// a std::map<string, Value> for every row.
class RowView {
public:
    RowView(const Row& row, const TableDef& def) : row_(&row), def_(&def) {}

    const Row& row() const { return *row_; }
    std::uint32_t page_number() const { return row_->page_number; }
    std::uint16_t slot_index() const { return row_->slot_index; }

    // Column number (TDEF logical id); out-of-range is null.
    const Value& value(std::size_t column_number) const;
    // Named lookup (linear, no allocation).  Unknown name returns nullptr.
    const Value* find(const std::string& name) const;
    bool is_null(const std::string& name) const;

private:
    const Row* row_;
    const TableDef* def_;
};

class Table;
class TableCursor;
class IndexCursor;

class Table {
public:
    TableDef def{};
    // Column/table/index property maps from the catalog LvProp blob.
    // Populated by Database::table()/create_table(); empty when the Table
    // was opened directly (constraint validation is then skipped).
    PropertyMaps properties{};
    bool has_properties = false;
    std::function<Page(std::uint32_t)> read_page;
    std::shared_ptr<void> db_; // Database::Impl
    // Total pages in the backing file.  0 means "unknown"; salvage then probes
    // until read_page returns an unused page.
    std::uint32_t page_count = 0;
    bool read_only = false;

    static Result<Table> open(std::uint32_t tdef_page,
                              const std::function<Page(std::uint32_t)>& rp,
                              std::uint32_t page_count = 0);

    Result<RowId> insert(const std::vector<Value>& values);
    Status update(RowId id, const std::vector<Value>& values);
    Status erase(RowId id);
    // Mark every live row deleted and rebuild the indexes once.  Much cheaper
    // than erasing row by row (which rebuilds an index per row) and keeps the
    // index live-set consistent with the table.
    Status clear();

    // collect data pages from owned map
    std::vector<std::uint32_t> data_pages() const;

    // Column lookup by name.  Returns -1 when absent.
    int column_index(const std::string& name) const;
    RowView view(const Row& row) const { return RowView(row, def); }

    // scan all live rows
    Result<std::vector<Row>> scan_rows() const;
    // Full read API.  report/lval_pages may be null.
    Result<std::vector<Row>> scan(const ScanOptions& options,
                                  ScanReport* report = nullptr,
                                  std::vector<LvalPage>* lval_pages = nullptr) const;
    // Diagnostic-only: deleted slots decoded the same way as legacy
    // Jet4Reader::readDeletedRows.
    Result<std::vector<Row>> scan_deleted_rows(ScanReport* report = nullptr) const;

    TableCursor cursor(ScanOptions options = {}) const;

    // Read one live row by physical id.  NotFound when the slot is empty,
    // deleted, or on a foreign page; decode errors propagate as CorruptFile.
    Result<Row> read_row(RowId id) const;

    // ---- Index-assisted reads (Phase 4) ---------------------------------
    // Keys are supplied in INDEX-column order and may be a prefix.
    Result<IndexCursor> index_cursor(const std::string& index_name) const;
    Result<IndexCursor> index_range_cursor(
        const std::string& index_name,
        const std::optional<std::vector<Value>>& start, bool start_inclusive,
        const std::optional<std::vector<Value>>& end, bool end_inclusive) const;
    // First row whose index entry matches the (possibly partial) key.
    Result<std::optional<Row>> find_first(
        const std::string& index_name,
        const std::vector<Value>& prefix_values) const;
    // All rows in the range, in index order (materialises the range).
    Result<std::vector<Row>> find_range(
        const std::string& index_name,
        const std::optional<std::vector<Value>>& start, bool start_inclusive,
        const std::optional<std::vector<Value>>& end, bool end_inclusive) const;

    // Rebuild one index from the live rows and persist the new root/counts
    // in the TDEF.  Requires an active transaction.
    Status reindex(const std::string& index_name);
};

// Streaming row cursor.  Decodes one row at a time and does not materialise
// the table, so imports can process arbitrarily large tables in bounded
// memory.  The cursor still plans the page list up front (and, for stale maps,
// one salvage pass), which is O(pages) integers, not O(rows) values.
class TableCursor {
public:
    TableCursor() = default;
    explicit TableCursor(Table table, ScanOptions opts = {});

    // Returns false when exhausted (no error) or when the page plan is empty.
    Result<bool> next(Row& out);

    const ScanReport& report() const { return report_; }
    const std::vector<LvalPage>& lval_pages() const { return lval_pages_; }
    const std::vector<LvalValueInfo>& lval_values() const { return lval_values_; }
    const Table& table() const { return table_; }

    void reset();
    void close();

private:
    void plan_salvage();

    Table table_{};
    ScanOptions opts_{};
    ScanReport report_{};
    std::vector<std::uint32_t> pages_{};
    std::set<std::uint32_t> seen_pages_{};
    std::vector<LvalPage> lval_pages_{};
    std::vector<LvalValueInfo> lval_values_{};
    std::vector<char> project_mask_{};
    std::size_t page_index_ = 0;
    std::uint16_t slot_index_ = 0;
    Page page_{};
    std::uint32_t current_page_ = 0;
    bool have_page_ = false;
    bool started_ = false;
    bool salvage_done_ = true;
    bool done_ = false;
};

} // namespace jet4
