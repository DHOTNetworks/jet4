#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "jet4/file.h"
#include "jet4/header.h"
#include "jet4/page.h"
#include "jet4/schema.h"
#include "jet4/status.h"
#include "jet4/tdef.h"
#include "jet4/table.h"

namespace jet4 {

class Transaction;

// What a repair actually did (Phase 7): which tables were rebuilt, which
// were quarantined (unreadable definition/rows — skipped, never fatal to
// the whole repair), how many rows were dropped (decode failures plus
// rows after a failed insert), and whether the raw-page fallback ran.
struct RepairReport {
    std::vector<std::string> tables_recovered;
    std::vector<std::string> tables_quarantined;
    std::uint64_t rows_dropped = 0;
    bool used_raw_fallback = false;
};

struct OpenOptions {
    // Reject every mutating call.  Read-only + paged is the import path.
    bool read_only = false;
    // Stream pages through an LRU cache instead of loading the whole file.
    // Only valid together with read_only; writers keep whole-file mode.
    bool paged = false;
    // Number of 4 KiB pages retained in the paged cache (default 256 = 1 MiB).
    std::size_t cache_pages = 256;
    // Take an advisory lock on "<path>.lock" (exclusive for writers, shared
    // for open(read_only)); fails with DatabaseBusy if held elsewhere.
    // Opt-in: opening a database in a read-only directory still works.
    bool lock_file = false;
};

class Database {
public:
    struct Impl {
        std::vector<Page> pages;
        DbHeader header{};
        std::string path;
        std::function<Page(std::uint32_t)> read_page;
        bool in_transaction = false;
        bool read_only = false;
        bool paged = false;
        std::uint32_t page_count = 0;
        std::shared_ptr<void> page_cache; // paged read backend
        std::map<std::string, std::uint32_t> table_tdef_pages;
        // Per-table hint of the last data page used for inserts.  Avoids a
        // full page scan for every row.
        std::unordered_map<std::uint32_t, std::uint32_t> last_data_page;
        // Catalog cache.  Built once from MSysObjects and invalidated by every
        // DDL/compact operation, so table lookup never rescans the catalog.
        std::vector<CatalogObject> catalog;
        bool catalog_valid = false;
        // High-water mark of handed-out LONG autonumbers per TDEF page.
        // Kept outside the page image so a transaction rollback leaves gaps
        // instead of reusing numbers (Jackcess keeps its counter in memory
        // the same way); seeded from the TDEF counter on first allocation.
        std::map<std::uint32_t, std::int32_t> autonumber_high_water;
        // Held for the lifetime of the Impl (Database + its Tables share it);
        // released by FileLock's destructor.
        std::shared_ptr<FileLock> lock_;
    };
    static Result<Database> create(const std::string& path, const std::string& template_path);
    static Result<Database> open(const std::string& path);
    static Result<Database> open(const std::string& path, const OpenOptions& options);

    Result<Transaction> begin();
    bool in_transaction() const;
    bool read_only() const;
    bool paged() const;
    std::uint32_t page_count() const;

    Result<Table> create_table(const TableDef& td);
    // Create a table while carrying the original catalog metadata (dates,
    // owner, flags, property blobs).  Used by compact/repair so a round trip
    // through a fresh template does not lose table properties.
    Result<Table> create_table(const TableDef& td, const CatalogMeta& meta);
    Result<Table> table(const std::string& name);
    Status commit();

    // ---- Schema / catalog API -------------------------------------------
    // Every row of MSysObjects, cached until the next DDL/compact.
    Result<std::vector<CatalogObject>> catalog();
    // User tables (type 1, non-system) with their parsed definition and
    // property maps.
    Result<std::vector<TableInfo>> tables();
    Result<std::optional<TableInfo>> table_info(const std::string& name);
    Result<PropertyMaps> properties(const CatalogObject& object);
    Result<std::vector<Relationship>> relationships();

    // Insert a non-table catalog object (query, form, report, module, ...)
    // preserving its original Id and property blob.  Used by compact/repair.
    Status add_catalog_object(const CatalogObject& object);

    // Update an existing catalog row (matched by Id) in place.  Used when a
    // compact copies database-level properties such as MSysDb.LvProp.
    Status update_catalog_object(const CatalogObject& object);

    // Copy non-table objects, database properties, relationships, saved
    // queries and ACL rows from `src` into this database.  All tables from
    // `src` must already have been recreated here; their source Ids are
    // remapped in the ACL table.  Requires an active transaction.
    Status copy_catalog_extras(Database& src);

    // Drop the cached catalog.  Callers must do this after mutating
    // MSysObjects directly.
    void invalidate_catalog();

    // ---- DDL -------------------------------------------------------------
    // All DDL methods require an active transaction (Database::begin()) and a
    // writable database.  Structural changes are applied in place so the
    // catalog Id (the TDEF page) stays stable; relationships, ACLs and saved
    // queries therefore keep resolving the same object.
    Status add_column(const std::string& table, const ColumnSpec& spec);
    Status drop_column(const std::string& table, const std::string& column);
    Status rename_column(const std::string& table, const std::string& from,
                         const std::string& to);

    Status create_index(const std::string& table, const IndexSpec& spec);
    Status drop_index(const std::string& table, const std::string& index);
    Status rename_index(const std::string& table, const std::string& from,
                        const std::string& to);

    Status rename_table(const std::string& from, const std::string& to);
    Status drop_table(const std::string& name);

    Status create_relationship(const Relationship& relationship);
    Status drop_relationship(const std::string& name);

    // Rebuild one index of a table from its live rows (Phase 4).  Requires
    // an active transaction.
    Status reindex(const std::string& table, const std::string& index);

    std::vector<Page>& pages();
    const DbHeader& header() const;

    static Status compact(const std::string& src, const std::string& dst, const std::string& template_path);
    static Status repair(const std::string& src, const std::string& dst, const std::string& template_path);
    static Status repair(const std::string& src, const std::string& dst,
                         const std::string& template_path, RepairReport& report);

private:
    std::shared_ptr<Impl> impl_;
    explicit Database(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
};

class Transaction {
    friend class Database;
public:
    Transaction(std::shared_ptr<Database::Impl> impl);
    Status commit();
    Status rollback();
    bool active() const { return active_; }
private:
    std::shared_ptr<Database::Impl> impl_;
    std::vector<Page> snapshot_;
    bool active_ = true;
};

} // namespace jet4