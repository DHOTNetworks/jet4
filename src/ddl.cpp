// Phase 3B: in-place schema DDL for Jet4.
//
// The TDEF page is the catalog identity of a table, so every structural
// change is applied to the existing definition instead of recreating the
// table.  That keeps relationships, ACLs and saved queries pointing at the
// same Id.  Only the affected TDEF fields and index/map structures change;
// existing row bodies stay valid because Jet rows carry their own column
// count and the null mask only covers columns that existed when the row was
// written.
//
// DDL requires an active Database::begin() transaction.  Nothing here writes
// the file directly; commit is still the single atomic durability point.

#include "jet4/database.h"
#include "jet4/allocator.h"
#include "jet4/endian.h"
#include "jet4/index.h"
#include "jet4/index_key.h"
#include "jet4/row.h"
#include "jet4/schema.h"
#include "jet4/table.h"
#include "jet4/tdef.h"
#include "jet4/usage_map.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace jet4 {
namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool iequals(const std::string& a, const std::string& b) {
    return lower_ascii(a) == lower_ascii(b);
}

Status require_writable(const Database::Impl& impl, bool need_tx) {
    if (impl.read_only) return Status(ErrorCode::ReadOnly, "database opened read-only");
    if (need_tx && !impl.in_transaction) {
        return Status(ErrorCode::NoActiveTransaction,
                      "DDL requires an active transaction");
    }
    return Status::Ok();
}

std::uint16_t default_size(std::uint16_t type) {
    switch (type) {
        case 0x01: return 1;   // BOOLEAN (null mask)
        case 0x02: return 1;   // BYTE
        case 0x03: return 2;   // INT
        case 0x04: return 4;   // LONG
        case 0x05: return 8;   // MONEY
        case 0x06: return 4;   // FLOAT
        case 0x07: return 8;   // DOUBLE
        case 0x08: return 8;   // SHORT_DATE_TIME
        case 0x0F: return 16;  // GUID
        case 0x13: return 8;   // BIG_INT
        case 0x14: return 42;  // EXT_DATE_TIME
        default:   return 255; // TEXT/BINARY/MEMO/OLE/NUMERIC
    }
}

bool naturally_variable(std::uint16_t type) {
    switch (type) {
        case 0x09: // BINARY
        case 0x0A: // TEXT
        case 0x0B: // OLE
        case 0x0C: // MEMO
        case 0x10: // NUMERIC
        case 0x11: // BIG_BINARY
        case 0x12: // COMPLEX
            return true;
        default:
            return false;
    }
}

// Append a row to a usage-map declaration page (inline map body).
// Mirrors Database::create_table's allocator so new index/LVAL maps are
// indistinguishable from file-authored ones.
std::pair<std::uint8_t, std::uint32_t> alloc_map_row(Database::Impl& impl,
                                                    const std::vector<std::uint8_t>& body) {
    auto actual_free_space = [](const Page& pg) -> std::uint16_t {
        const std::uint16_t nr = pg.num_rows();
        const std::uint16_t slot_end = static_cast<std::uint16_t>(14 + 2 * nr);
        if (nr == 0) return static_cast<std::uint16_t>(PAGE_SIZE - slot_end);
        const std::uint16_t last = pg.slot_offset(static_cast<std::size_t>(nr - 1));
        if (last > PAGE_SIZE || last < slot_end) return 0;
        return static_cast<std::uint16_t>(last - slot_end);
    };
    for (auto& pg : impl.pages) {
        if (pg.number < 2 || !is_usage_map_declaration_page(pg)) continue;
        const std::uint16_t nr = pg.num_rows();
        if (nr >= 255) continue;
        if (body.size() + 2 > actual_free_space(pg)) continue;
        std::uint16_t new_start = (nr == 0) ? PAGE_SIZE
            : static_cast<std::uint16_t>(pg.slot_offset(static_cast<std::size_t>(nr - 1)));
        if (new_start < body.size() + 2) continue;
        new_start = static_cast<std::uint16_t>(new_start - body.size());
        if (new_start < 14 + 2 * (nr + 1)) continue;
        std::memcpy(pg.data.data() + new_start, body.data(), body.size());
        write_u16_le(pg.data.data() + 14 + 2 * nr, new_start);
        write_u16_le(pg.data.data() + 12, static_cast<std::uint16_t>(nr + 1));
        write_u16_le(pg.data.data() + 2,
                     static_cast<std::uint16_t>(new_start - (14 + 2 * (nr + 1))));
        return {static_cast<std::uint8_t>(nr), pg.number};
    }
    std::uint32_t n = alloc_page(impl.pages);
    if (n == 0) return {0, 0};
    Page& pg = impl.pages[n];
    pg.data.fill(0);
    pg.data[0] = 0x01;
    pg.data[1] = 0x01;
    write_u16_le(pg.data.data() + 2, 4082);
    write_u32_le(pg.data.data() + 4, 0);
    if (body.size() + 2 > actual_free_space(pg)) return {0, 0};
    std::uint16_t new_start = static_cast<std::uint16_t>(PAGE_SIZE - body.size());
    std::memcpy(pg.data.data() + new_start, body.data(), body.size());
    write_u16_le(pg.data.data() + 14, new_start);
    write_u16_le(pg.data.data() + 12, 1);
    write_u16_le(pg.data.data() + 2, static_cast<std::uint16_t>(new_start - 16));
    return {0, n};
}

std::pair<std::uint8_t, std::uint32_t> new_inline_map(Database::Impl& impl) {
    std::vector<std::uint8_t> body(69, 0);
    body[0] = 0x00; // MAP_TYPE_INLINE
    return alloc_map_row(impl, body);
}

void init_index_root(Database::Impl& impl, std::uint32_t root,
                     std::uint32_t tdef_page) {
    Page& pg = impl.pages[root];
    pg.data.fill(0);
    pg.data[0] = 0x04;
    pg.data[1] = 0x01;
    write_u16_le(pg.data.data() + 2, 3616);
    write_u32_le(pg.data.data() + 4, tdef_page);
    write_u16_le(pg.data.data() + 24, 0);
    pg.data[26] = 0;
}

void collect_index_pages(const std::function<Page(std::uint32_t)>& read_page,
                         std::uint32_t root, std::vector<std::uint32_t>& out) {
    std::vector<std::uint32_t> stack{root};
    std::set<std::uint32_t> seen;
    while (!stack.empty()) {
        std::uint32_t p = stack.back();
        stack.pop_back();
        if (p == 0 || !seen.insert(p).second) continue;
        Page pg = read_page(p);
        if (pg.type() != 0x03 && pg.type() != 0x04) continue;
        auto info = parse_index_page(pg);
        if (!info.ok()) continue;
        out.push_back(p);
        if (pg.type() == 0x03) {
            for (auto it = info.value().child_pages.rbegin();
                 it != info.value().child_pages.rend(); ++it) {
                stack.push_back(*it);
            }
            if (info.value().child_tail_page != 0) stack.push_back(info.value().child_tail_page);
        }
    }
}

void free_page(std::vector<Page>& pages, std::uint32_t p) {
    if (p < 2 || p >= pages.size()) return;
    pages[p].data.fill(0);
    pages[p].dirty = true;
    (void)global_set_page_used(pages, p, false);
}

void free_index_tree(Database::Impl& impl, std::uint32_t root) {
    std::vector<std::uint32_t> pages;
    collect_index_pages([&](std::uint32_t n) {
        if (n >= impl.pages.size()) { Page p; p.number = n; p.data.fill(0); return p; }
        return impl.pages[n];
    }, root, pages);
    for (std::uint32_t p : pages) free_page(impl.pages, p);
}

void free_tdef_chain(Database::Impl& impl, std::uint32_t root) {
    std::set<std::uint32_t> seen;
    std::uint32_t cur = root;
    while (cur != 0 && cur < impl.pages.size() && seen.insert(cur).second) {
        Page& pg = impl.pages[cur];
        if (pg.type() != 0x02) break;
        std::uint32_t next = read_u32_le(pg.data.data() + 4);
        free_page(impl.pages, cur);
        cur = next;
    }
}

// Usage maps can be stale, so dropping a table also sweeps every remaining
// data/index page that still points at its TDEF.  This prevents orphan pages
// after a drop without touching map declaration pages (which may be shared).
void free_orphan_table_pages(Database::Impl& impl, std::uint32_t tdef_page) {
    for (std::uint32_t n = 2; n < impl.pages.size(); ++n) {
        Page& pg = impl.pages[n];
        const std::uint8_t type = pg.type();
        if (type != 0x01 && type != 0x03 && type != 0x04) continue;
        if (type == 0x01 && is_usage_map_declaration_page(pg)) continue;
        if (pg.tdef_page() != tdef_page) continue;
        free_page(impl.pages, n);
    }
}

void free_reference_map_pages(Database::Impl& impl, std::uint32_t map_page,
                              std::uint8_t map_row) {
    if (map_page < 2 || map_page >= impl.pages.size()) return;
    auto m = read_usage_map(impl.pages[map_page], map_row, false);
    if (!m.ok() || !m.value().is_reference) return;
    for (std::uint32_t p : m.value().map_pages) free_page(impl.pages, p);
}

void map_set(std::vector<Page>& pages, std::uint32_t map_page, std::uint8_t map_row,
             std::uint32_t target, bool used) {
    if (map_page == 0) return;
    (void)usage_map_set(pages, map_page, map_row, target, used);
}

struct LvalFree {
    std::uint16_t column_number = 0;
    std::uint32_t page = 0;
};

// Free every page owned by a table.  Map declaration pages are intentionally
// not freed: several tables can share one declaration page, and leaving a
// now-unused row there is harmless.  Reference-map bitmap pages are private
// to their map and are released.
void free_table_storage(Database::Impl& impl, TableDef& td,
                        const std::vector<LvalPage>& lvals) {
    auto release_map = [&](std::uint32_t mp, std::uint8_t mr) {
        free_reference_map_pages(impl, mp, mr);
    };

    // Data pages.
    Table t;
    t.def = td;
    t.read_page = impl.read_page;
    t.page_count = static_cast<std::uint32_t>(impl.pages.size());
    for (std::uint32_t p : t.data_pages()) free_page(impl.pages, p);

    // Indexes.
    for (auto& idx : td.indexes) {
        free_index_tree(impl, idx.root_page);
        release_map(idx.owned_page, idx.owned_row);
    }

    // Long-value pages.
    for (const auto& lv : lvals) {
        free_page(impl.pages, lv.page);
        for (const auto& lr : td.lval_refs) {
            if (lr.column_number == lv.column_number) {
                map_set(impl.pages, lr.owned_page, lr.owned_row, lv.page, false);
                map_set(impl.pages, lr.free_page, lr.free_row, lv.page, false);
            }
        }
    }
    for (const auto& lr : td.lval_refs) {
        release_map(lr.owned_page, lr.owned_row);
        release_map(lr.free_page, lr.free_row);
    }

    release_map(td.owned_page, td.owned_row);
    release_map(td.free_page, td.free_row);

    free_orphan_table_pages(impl, td.tdef_page);
    free_tdef_chain(impl, td.tdef_page);
}

Result<Table> open_table(const std::shared_ptr<Database::Impl>& impl,
                        std::uint32_t tdef_page) {
    auto t = Table::open(tdef_page, impl->read_page, impl->page_count);
    if (!t.ok()) return t.status();
    t.value().db_ = impl;
    t.value().read_only = impl->read_only;
    return t;
}

Result<std::vector<Row>> read_all_rows(const std::shared_ptr<Database::Impl>& impl,
                                      const TableDef& td,
                                      std::vector<LvalPage>* lvals = nullptr) {
    auto t = open_table(impl, td.tdef_page);
    if (!t.ok()) return t.status();
    ScanOptions opts;
    return t.value().scan(opts, nullptr, lvals);
}

// User DDL must never rewrite the Access system tables (MSysObjects,
// MSysRelationships, MSysACEs, ...).  Read/compact/repair may preserve them,
// but schema edits are restricted to normal tables.
Status guard_user_table(const TableInfo& info) {
    if (info.object.is_system()) {
        return Status(ErrorCode::InvalidArgument,
                      "system table cannot be modified: " + info.object.name);
    }
    return Status::Ok();
}

Status write_definition(Database::Impl& impl, TableDef& td) {
    auto st = write_tdef(impl.pages, td);
    if (!st.ok()) return st;
    write_header(impl.pages[0].data.data(), impl.header);
    return Status::Ok();
}

int find_column_index(const TableDef& td, const std::string& name) {
    for (std::size_t i = 0; i < td.columns.size(); ++i) {
        if (iequals(td.columns[i].name, name)) return static_cast<int>(i);
    }
    return -1;
}

int find_index_index(const TableDef& td, const std::string& name) {
    for (std::size_t i = 0; i < td.indexes.size(); ++i) {
        if (iequals(td.indexes[i].name, name)) return static_cast<int>(i);
    }
    return -1;
}

std::uint32_t next_synthetic_id(const std::vector<CatalogObject>& cat) {
    std::int32_t max_negative = INT_MIN;
    for (const auto& o : cat) {
        if (o.id < 0 && o.id > max_negative) max_negative = o.id;
    }
    return static_cast<std::uint32_t>(max_negative + 1);
}

bool catalog_name_exists(const std::vector<CatalogObject>& cat,
                         const std::string& name) {
    for (const auto& o : cat) {
        if (iequals(o.name, name)) return true;
    }
    return false;
}

bool text_mentions(const std::string& text, const std::string& name) {
    if (name.empty()) return false;
    return lower_ascii(text).find(lower_ascii(name)) != std::string::npos;
}

// Saved queries can refer to tables/columns.  Their SQL is stored in
// MSysQueries, so a substring check is a deliberately conservative guard: a
// false positive blocks DDL instead of silently breaking a query.
Status guard_query_references(Database::Impl& impl, const std::string& name) {
    auto cat = Table::open(2, impl.read_page, impl.page_count);
    if (!cat.ok()) return Status::Ok();
    // Find MSysQueries by name through the catalog.
    auto rows = cat.value().scan_rows();
    if (!rows.ok()) return Status::Ok();
    std::uint32_t queries_page = 0;
    for (const auto& r : rows.value()) {
        if (r.values.size() > 3 &&
            std::holds_alternative<std::int16_t>(r.values[3]) &&
            std::get<std::int16_t>(r.values[3]) == 1) {
            std::string n;
            if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2]))
                n = std::get<std::string>(r.values[2]);
            if (iequals(n, "MSysQueries") && std::holds_alternative<std::int32_t>(r.values[0])) {
                queries_page = static_cast<std::uint32_t>(std::get<std::int32_t>(r.values[0]));
                break;
            }
        }
    }
    if (queries_page == 0) return Status::Ok();
    auto qtable = Table::open(queries_page, impl.read_page, impl.page_count);
    if (!qtable.ok()) return Status::Ok();
    auto qrows = qtable.value().scan_rows();
    if (!qrows.ok()) return Status::Ok();
    for (const auto& r : qrows.value()) {
        for (const auto& v : r.values) {
            if (const auto* s = std::get_if<std::string>(&v)) {
                if (text_mentions(*s, name)) {
                    return Status(ErrorCode::InvalidArgument,
                                  "saved query references '" + name +
                                      "'; drop or update the query first");
                }
            }
        }
    }
    return Status::Ok();
}

// Forms/reports/macros/modules are preserved but not editable.  Their event
// code and saved layouts can contain table/field names, so structural changes
// that could invalidate them are rejected rather than silently breaking them.
Status guard_out_of_scope_objects(Database::Impl& impl) {
    auto t = Table::open(2, impl.read_page, impl.page_count);
    if (!t.ok()) return t.status();
    auto rows = t.value().scan_rows();
    if (!rows.ok()) return rows.status();
    for (const auto& r : rows.value()) {
        if (r.values.size() <= 3) continue;
        if (!std::holds_alternative<std::int16_t>(r.values[3])) continue;
        const auto type = std::get<std::int16_t>(r.values[3]);
        const bool out_of_scope =
            type == -32768 || type == -32764 || type == -32766 || type == -32761;
        if (!out_of_scope) continue;
        std::string name;
        if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2]))
            name = std::get<std::string>(r.values[2]);
        return Status(ErrorCode::InvalidArgument,
                      "database contains non-editable object '" + name +
                          "'; structural DDL is blocked to preserve it");
    }
    return Status::Ok();
}

Status guard_structural_change(Database::Impl& impl, const std::string& object_name) {
    auto q = guard_query_references(impl, object_name);
    if (!q.ok()) return q;
    return guard_out_of_scope_objects(impl);
}

Status erase_matching_rows(Table& table, const std::string& column,
                           const std::string& value) {
    const int col = table.column_index(column);
    if (col < 0) return Status(ErrorCode::NotFound, "system table column missing: " + column);
    auto rows = table.scan_rows();
    if (!rows.ok()) return rows.status();
    for (const auto& r : rows.value()) {
        if (static_cast<std::size_t>(col) >= r.values.size()) continue;
        const auto* s = std::get_if<std::string>(&r.values[static_cast<std::size_t>(col)]);
        if (s == nullptr || !iequals(*s, value)) continue;
        auto st = table.erase(RowId{r.page_number, r.slot_index});
        if (!st.ok()) return st;
    }
    return Status::Ok();
}

Status erase_catalog_row(const std::shared_ptr<Database::Impl>& impl,
                         const CatalogObject& obj) {
    auto t = open_table(impl, 2);
    if (!t.ok()) return t.status();
    return t.value().erase(RowId{obj.row_page, obj.row_slot});
}

Status erase_aces(const std::shared_ptr<Database::Impl>& impl,
                  std::int32_t object_id) {
    auto aces = Table::open(2, impl->read_page, impl->page_count);
    if (!aces.ok()) return Status::Ok();
    // Locate MSysACEs via the catalog.
    auto rows = aces.value().scan_rows();
    if (!rows.ok()) return Status::Ok();
    std::uint32_t aces_page = 0;
    for (const auto& r : rows.value()) {
        if (r.values.size() <= 3) continue;
        if (!std::holds_alternative<std::int16_t>(r.values[3]) ||
            std::get<std::int16_t>(r.values[3]) != 1) continue;
        std::string n;
        if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2]))
            n = std::get<std::string>(r.values[2]);
        if (iequals(n, "MSysACEs") && std::holds_alternative<std::int32_t>(r.values[0])) {
            aces_page = static_cast<std::uint32_t>(std::get<std::int32_t>(r.values[0]));
            break;
        }
    }
    if (aces_page == 0) return Status::Ok();
    auto t = open_table(impl, aces_page);
    if (!t.ok()) return t.status();
    const int id_col = t.value().column_index("ObjectId");
    if (id_col < 0) return Status::Ok();
    auto arows = t.value().scan_rows();
    if (!arows.ok()) return arows.status();
    for (const auto& r : arows.value()) {
        if (static_cast<std::size_t>(id_col) >= r.values.size()) continue;
        const auto* id = std::get_if<std::int32_t>(&r.values[static_cast<std::size_t>(id_col)]);
        if (id == nullptr || *id != object_id) continue;
        auto st = t.value().erase(RowId{r.page_number, r.slot_index});
        if (!st.ok()) return st;
    }
    return Status::Ok();
}

// Copy the access-control entries of an existing catalog object onto a new
// one.  New non-table objects inherit permissions the same way Jackcess
// RelationshipCreator copies the parent SIDs.
void set_named(TableDef& td, std::vector<Value>& vals, const std::string& name,
               Value value);

Status clone_aces(const std::shared_ptr<Database::Impl>& impl,
                  std::int32_t source_id, std::int32_t dest_id) {
    if (source_id == 0 || dest_id == 0 || source_id == dest_id) return Status::Ok();
    auto cat = Table::open(2, impl->read_page, impl->page_count);
    if (!cat.ok()) return Status::Ok();
    auto rows = cat.value().scan_rows();
    if (!rows.ok()) return Status::Ok();
    std::uint32_t aces_page = 0;
    for (const auto& r : rows.value()) {
        if (r.values.size() <= 3) continue;
        if (!std::holds_alternative<std::int16_t>(r.values[3]) ||
            std::get<std::int16_t>(r.values[3]) != 1) continue;
        std::string n;
        if (r.values.size() > 2 && std::holds_alternative<std::string>(r.values[2]))
            n = std::get<std::string>(r.values[2]);
        if (iequals(n, "MSysACEs") && std::holds_alternative<std::int32_t>(r.values[0])) {
            aces_page = static_cast<std::uint32_t>(std::get<std::int32_t>(r.values[0]));
            break;
        }
    }
    if (aces_page == 0) return Status::Ok();
    auto t = open_table(impl, aces_page);
    if (!t.ok()) return Status::Ok();
    const int id_col = t.value().column_index("ObjectId");
    if (id_col < 0) return Status::Ok();
    auto arows = t.value().scan_rows();
    if (!arows.ok()) return arows.status();
    std::vector<Row> source_rows;
    for (auto& r : arows.value()) {
        if (static_cast<std::size_t>(id_col) >= r.values.size()) continue;
        const auto* id = std::get_if<std::int32_t>(&r.values[static_cast<std::size_t>(id_col)]);
        if (id == nullptr || *id != source_id) continue;
        source_rows.push_back(std::move(r));
    }
    for (auto& r : source_rows) {
        std::vector<Value> vals = std::move(r.values);
        set_named(t.value().def, vals, "ObjectId", dest_id);
        auto ir = t.value().insert(vals);
        if (!ir.ok()) return ir.status();
    }
    return Status::Ok();
}

void set_named(TableDef& td, std::vector<Value>& vals, const std::string& name,
               Value value) {
    for (const auto& c : td.columns) {
        if (!iequals(c.name, name)) continue;
        if (vals.size() <= c.column_number) vals.resize(c.column_number + 1);
        vals[c.column_number] = std::move(value);
        return;
    }
}

std::string value_string(const std::vector<Value>& vals, std::uint16_t column_number) {
    if (column_number >= vals.size()) return {};
    if (const auto* s = std::get_if<std::string>(&vals[column_number])) return *s;
    return {};
}

bool index_covers_column(const IndexDef& idx, std::uint16_t column_number) {
    return std::find(idx.column_numbers.begin(), idx.column_numbers.end(),
                     column_number) != idx.column_numbers.end();
}

bool relationship_uses_column(const Relationship& rel, const std::string& table,
                              const std::string& column) {
    for (const auto& c : rel.columns) {
        if (iequals(rel.from_table, table) && iequals(c.from_column, column)) return true;
        if (iequals(rel.to_table, table) && iequals(c.to_column, column)) return true;
    }
    return false;
}

} // anon

// ---------------------------------------------------------------------------
// Columns
// ---------------------------------------------------------------------------

Status Database::add_column(const std::string& table, const ColumnSpec& spec) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;
    auto info = table_info(table);
    if (!info.ok()) return info.status();
    if (!info.value().has_value()) return Status(ErrorCode::NotFound, "table not found: " + table);
    auto editable = guard_user_table(*info.value());
    if (!editable.ok()) return editable;
    if (spec.name.empty()) return Status(ErrorCode::InvalidArgument, "column name is empty");

    TableDef& td = info.value()->def;
    if (find_column_index(td, spec.name) >= 0) {
        return Status(ErrorCode::AlreadyExists, "column already exists: " + spec.name);
    }
    if (td.max_columns >= 255) {
        return Status(ErrorCode::InvalidArgument, "table already has 255 columns");
    }

    ColumnDef c;
    c.name = spec.name;
    c.type = spec.type;
    c.size = spec.size ? spec.size : default_size(spec.type);
    c.flags = spec.flags;
    const bool fixed = spec.fixed_length.value_or(!naturally_variable(spec.type));
    if (fixed) c.flags = static_cast<std::uint8_t>(c.flags | 0x01);
    else c.flags = static_cast<std::uint8_t>(c.flags & ~0x01);
    c.ext_flags = spec.ext_flags;
    c.column_number = td.max_columns;
    c.column_id = c.column_number;
    td.max_columns = static_cast<std::uint16_t>(td.max_columns + 1);
    c.fixed = (c.flags & 0x01) != 0;
    if (c.fixed) {
        // BOOLEAN lives only in the null mask and never consumes fixed data
        // (Jackcess ColumnImpl.storeInNullMask()).  Other fixed columns are
        // packed after the highest existing fixed end.
        if (c.type == 0x01) {
            c.fixed_data_offset = 0;
        } else {
            std::uint16_t end = 0;
            for (const auto& other : td.columns) {
                if (!other.fixed || other.type == 0x01) continue;
                end = std::max<std::uint16_t>(
                    end, static_cast<std::uint16_t>(other.fixed_data_offset + other.size));
            }
            c.fixed_data_offset = end;
        }
        c.variable_table_index = 0;
    } else {
        c.variable_table_index = td.num_variable_columns;
        td.num_variable_columns = static_cast<std::uint16_t>(td.num_variable_columns + 1);
    }
    if (c.is_text_type()) {
        c.precision_scale_or_sort =
            static_cast<std::uint32_t>(spec.sort_order & 0xFFFFu) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(spec.sort_order_version)) << 24);
    } else if (c.type == 0x10) {
        c.precision_scale_or_sort =
            static_cast<std::uint32_t>(spec.precision) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(spec.scale)) << 8);
    } else {
        c.precision_scale_or_sort = 0;
    }

    // Long-value columns get two usage-map rows (owned + free space).
    if (c.is_long_value_type()) {
        auto m1 = new_inline_map(*impl_);
        auto m2 = new_inline_map(*impl_);
        if (m1.second == 0 || m2.second == 0)
            return Status(ErrorCode::DatabaseFull, "no usage-map page for LVAL column");
        LvalRef lr;
        lr.column_number = c.column_number;
        lr.owned_row = m1.first;
        lr.owned_page = m1.second;
        lr.free_row = m2.first;
        lr.free_page = m2.second;
        td.lval_refs.push_back(lr);
    }

    td.columns.push_back(c);
    auto w = write_definition(*impl_, td);
    if (!w.ok()) return w;

    // Existing rows are intentionally not rewritten.  They carry their own
    // column count; the new column reads as null exactly like Jackcess
    // TableUpdater.addColumn.

    if (!spec.properties.empty()) {
        info.value()->properties.column(spec.name) = spec.properties;
        auto enc = encode_property_maps(info.value()->properties);
        if (!enc.ok()) return enc.status();
        info.value()->object.lv_prop = enc.value();
        auto st = update_catalog_object(info.value()->object);
        if (!st.ok()) return st;
    }
    invalidate_catalog();
    return Status::Ok();
}

Status Database::drop_column(const std::string& table, const std::string& column) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;
    auto info = table_info(table);
    if (!info.ok()) return info.status();
    if (!info.value().has_value()) return Status(ErrorCode::NotFound, "table not found: " + table);
    auto editable = guard_user_table(*info.value());
    if (!editable.ok()) return editable;

    TableDef& td = info.value()->def;
    const int ci = find_column_index(td, column);
    if (ci < 0) return Status(ErrorCode::NotFound, "column not found: " + column);
    if (td.columns.size() <= 1) {
        return Status(ErrorCode::InvalidArgument, "cannot drop the last column");
    }
    const ColumnDef victim = td.columns[static_cast<std::size_t>(ci)];

    for (const auto& idx : td.indexes) {
        if (index_covers_column(idx, victim.column_number)) {
            return Status(ErrorCode::InvalidArgument,
                          "index '" + idx.name + "' uses column '" + column +
                              "'; drop the index first");
        }
    }
    auto rels = relationships();
    if (!rels.ok()) return rels.status();
    for (const auto& rel : rels.value()) {
        if (relationship_uses_column(rel, table, column)) {
            return Status(ErrorCode::InvalidArgument,
                          "relationship '" + rel.name + "' uses column '" + column +
                              "'; drop the relationship first");
        }
    }
    auto guard = guard_structural_change(*impl_, column);
    if (!guard.ok()) return guard;

    // Reclaim long-value pages belonging to the dropped column.  Their row
    // bodies still contain the old offsets until they are rewritten, but the
    // new definition no longer decodes that column.
    if (victim.is_long_value_type()) {
        std::vector<LvalPage> lvals;
        auto rows = read_all_rows(impl_, td, &lvals);
        if (!rows.ok()) return rows.status();
        const LvalRef* lr = nullptr;
        for (const auto& cand : td.lval_refs) {
            if (cand.column_number == victim.column_number) { lr = &cand; break; }
        }
        for (const auto& lv : lvals) {
            if (lv.column_number != victim.column_number) continue;
            if (lr != nullptr) {
                map_set(impl_->pages, lr->owned_page, lr->owned_row, lv.page, false);
                map_set(impl_->pages, lr->free_page, lr->free_row, lv.page, false);
            }
            free_page(impl_->pages, lv.page);
        }
        if (lr != nullptr) {
            free_reference_map_pages(*impl_, lr->owned_page, lr->owned_row);
            free_reference_map_pages(*impl_, lr->free_page, lr->free_row);
        }
    }

    td.columns.erase(td.columns.begin() + ci);
    // Remove only the dropped column's LVAL map references.  max_columns and
    // num_variable_columns keep their high-water marks, matching Access.
    td.lval_refs.erase(
        std::remove_if(td.lval_refs.begin(), td.lval_refs.end(),
                       [&](const LvalRef& lr) {
                           return lr.column_number == victim.column_number;
                       }),
        td.lval_refs.end());

    auto w = write_definition(*impl_, td);
    if (!w.ok()) return w;

    info.value()->properties.erase_column(column);
    auto enc = encode_property_maps(info.value()->properties);
    if (!enc.ok()) return enc.status();
    info.value()->object.lv_prop = enc.value();
    auto st = update_catalog_object(info.value()->object);
    if (!st.ok()) return st;
    invalidate_catalog();
    return Status::Ok();
}

Status Database::rename_column(const std::string& table, const std::string& from,
                               const std::string& to) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;
    auto info = table_info(table);
    if (!info.ok()) return info.status();
    if (!info.value().has_value()) return Status(ErrorCode::NotFound, "table not found: " + table);
    auto editable = guard_user_table(*info.value());
    if (!editable.ok()) return editable;
    if (to.empty()) return Status(ErrorCode::InvalidArgument, "new column name is empty");

    TableDef& td = info.value()->def;
    const int ci = find_column_index(td, from);
    if (ci < 0) return Status(ErrorCode::NotFound, "column not found: " + from);
    if (find_column_index(td, to) >= 0) {
        return Status(ErrorCode::AlreadyExists, "column already exists: " + to);
    }
    auto guard = guard_structural_change(*impl_, from);
    if (!guard.ok()) return guard;

    td.columns[static_cast<std::size_t>(ci)].name = to;
    auto w = write_definition(*impl_, td);
    if (!w.ok()) return w;

    info.value()->properties.rename_column(from, to);
    auto enc = encode_property_maps(info.value()->properties);
    if (!enc.ok()) return enc.status();
    info.value()->object.lv_prop = enc.value();
    auto st = update_catalog_object(info.value()->object);
    if (!st.ok()) return st;

    // Keep relationship metadata in sync with the new field name.
    auto rt = this->table("MSysRelationships");
    if (rt.ok()) {
        const int from_col = rt.value().column_index("szReferencedColumn");
        const int to_col = rt.value().column_index("szColumn");
        const int from_table_col = rt.value().column_index("szReferencedObject");
        const int to_table_col = rt.value().column_index("szObject");
        auto rows = rt.value().scan_rows();
        if (rows.ok()) {
            for (const auto& r : rows.value()) {
                std::vector<Value> vals = r.values;
                bool changed = false;
                if (from_col >= 0 && to_table_col >= 0 &&
                    iequals(value_string(vals, static_cast<std::uint16_t>(from_table_col)), table) &&
                    iequals(value_string(vals, static_cast<std::uint16_t>(from_col)), from)) {
                    set_named(rt.value().def, vals, "szReferencedColumn", to);
                    changed = true;
                }
                if (to_col >= 0 && from_table_col >= 0 &&
                    iequals(value_string(vals, static_cast<std::uint16_t>(to_table_col)), table) &&
                    iequals(value_string(vals, static_cast<std::uint16_t>(to_col)), from)) {
                    set_named(rt.value().def, vals, "szColumn", to);
                    changed = true;
                }
                if (!changed) continue;
                auto us = rt.value().update(RowId{r.page_number, r.slot_index}, vals);
                if (!us.ok()) return us;
            }
        }
    }
    invalidate_catalog();
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// Indexes
// ---------------------------------------------------------------------------

Status Database::create_index(const std::string& table, const IndexSpec& spec) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;
    auto info = table_info(table);
    if (!info.ok()) return info.status();
    if (!info.value().has_value()) return Status(ErrorCode::NotFound, "table not found: " + table);
    auto editable = guard_user_table(*info.value());
    if (!editable.ok()) return editable;
    if (spec.name.empty()) return Status(ErrorCode::InvalidArgument, "index name is empty");
    if (spec.columns.empty()) return Status(ErrorCode::InvalidArgument, "index has no columns");

    TableDef& td = info.value()->def;
    if (find_index_index(td, spec.name) >= 0) {
        return Status(ErrorCode::AlreadyExists, "index already exists: " + spec.name);
    }

    IndexDef idx;
    idx.name = spec.name;
    idx.physical_index_number = static_cast<std::uint32_t>(td.indexes.size());
    idx.unique = spec.unique || spec.primary_key;
    idx.primary_key = spec.primary_key;
    idx.ignore_nulls = spec.ignore_nulls;
    for (std::size_t i = 0; i < spec.columns.size(); ++i) {
        const int ci = find_column_index(td, spec.columns[i]);
        if (ci < 0) return Status(ErrorCode::NotFound, "index column not found: " + spec.columns[i]);
        idx.column_numbers.push_back(td.columns[static_cast<std::size_t>(ci)].column_number);
        idx.descending.push_back(i < spec.descending.size() ? spec.descending[i] : false);
    }
    idx.num_columns = static_cast<std::uint16_t>(idx.column_numbers.size());

    // Read and validate before allocating anything so a rejected unique key
    // leaves the transaction untouched.
    auto rows = read_all_rows(impl_, td);
    if (!rows.ok()) return rows.status();
    if (idx.unique) {
        std::set<Bytes> keys;
        for (const auto& r : rows.value()) {
            // All-null entries are never duplicates (Jackcess prepareAddRow);
            // a primary-key index additionally rejects nulls outright.
            const bool null_entry = index_entry_is_null(td, idx, r.values);
            if (idx.primary_key && !null_entry) {
                for (std::uint16_t colnum : idx.column_numbers) {
                    const ColumnDef* col = nullptr;
                    for (const auto& c : td.columns) if (c.column_number == colnum) { col = &c; break; }
                    if (col != nullptr && col->type == 0x01) continue;
                    if (colnum >= r.values.size() ||
                        std::holds_alternative<std::monostate>(r.values[colnum])) {
                        return Status(ErrorCode::InvalidArgument,
                                      "null value in primary key column");
                    }
                }
            }
            if (null_entry) continue;
            auto k = encode_index_key(td, idx, r.values);
            if (!k.ok()) return k.status();
            if (!keys.insert(k.value()).second) {
                return Status(ErrorCode::DuplicateKey,
                              "duplicate key for unique index '" + spec.name + "'");
            }
        }
    }

    auto map = new_inline_map(*impl_);
    if (map.second == 0) return Status(ErrorCode::DatabaseFull, "no usage-map page for index");
    idx.owned_row = map.first;
    idx.owned_page = map.second;
    idx.root_page = alloc_page(impl_->pages);
    if (idx.root_page == 0) return Status(ErrorCode::DatabaseFull, "no page for index root");
    init_index_root(*impl_, idx.root_page, td.tdef_page);
    auto ms = usage_map_set(impl_->pages, idx.owned_page, idx.owned_row,
                            idx.root_page, true);
    if (!ms.ok()) return ms;

    td.indexes.push_back(idx);
    auto w = write_definition(*impl_, td);
    if (!w.ok()) return w;

    auto rb = rebuild_index(td, td.indexes.back(), rows.value(), impl_->pages);
    if (!rb.ok()) return rb.status();
    auto w2 = write_definition(*impl_, td);
    if (!w2.ok()) return w2;

    if (!spec.properties.empty()) {
        info.value()->properties.index(spec.name) = spec.properties;
        auto enc = encode_property_maps(info.value()->properties);
        if (!enc.ok()) return enc.status();
        info.value()->object.lv_prop = enc.value();
        auto st = update_catalog_object(info.value()->object);
        if (!st.ok()) return st;
    }
    invalidate_catalog();
    return Status::Ok();
}

Status Database::drop_index(const std::string& table, const std::string& index) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;
    auto info = table_info(table);
    if (!info.ok()) return info.status();
    if (!info.value().has_value()) return Status(ErrorCode::NotFound, "table not found: " + table);
    auto editable = guard_user_table(*info.value());
    if (!editable.ok()) return editable;

    TableDef& td = info.value()->def;
    const int ii = find_index_index(td, index);
    if (ii < 0) return Status(ErrorCode::NotFound, "index not found: " + index);
    IndexDef victim = td.indexes[static_cast<std::size_t>(ii)];

    auto rels = relationships();
    if (rels.ok()) {
        for (const auto& rel : rels.value()) {
            if (!iequals(rel.name, index)) continue;
            return Status(ErrorCode::InvalidArgument,
                          "a relationship named '" + index + "' exists");
        }
        // A RI relationship depends on the unique index covering its primary
        // columns even when the relationship has a different name.
        for (const auto& rel : rels.value()) {
            if (!rel.referential_integrity()) continue;
            if (!iequals(rel.from_table, table)) continue;
            if (victim.column_numbers.size() != rel.columns.size()) continue;
            bool match = true;
            for (std::size_t i = 0; i < rel.columns.size(); ++i) {
                const int ci = find_column_index(td, rel.columns[i].from_column);
                if (ci < 0 ||
                    td.columns[static_cast<std::size_t>(ci)].column_number !=
                        victim.column_numbers[i]) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return Status(ErrorCode::InvalidArgument,
                              "index '" + index + "' supports relationship '" +
                                  rel.name + "'; drop the relationship first");
            }
        }
    }

    free_index_tree(*impl_, victim.root_page);
    free_reference_map_pages(*impl_, victim.owned_page, victim.owned_row);
    td.indexes.erase(td.indexes.begin() + ii);
    for (std::size_t i = 0; i < td.indexes.size(); ++i) {
        td.indexes[i].physical_index_number = static_cast<std::uint32_t>(i);
    }
    auto w = write_definition(*impl_, td);
    if (!w.ok()) return w;

    info.value()->properties.erase_index(index);
    auto enc = encode_property_maps(info.value()->properties);
    if (!enc.ok()) return enc.status();
    info.value()->object.lv_prop = enc.value();
    auto st = update_catalog_object(info.value()->object);
    if (!st.ok()) return st;
    invalidate_catalog();
    return Status::Ok();
}

Status Database::rename_index(const std::string& table, const std::string& from,
                              const std::string& to) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;
    auto info = table_info(table);
    if (!info.ok()) return info.status();
    if (!info.value().has_value()) return Status(ErrorCode::NotFound, "table not found: " + table);
    auto editable = guard_user_table(*info.value());
    if (!editable.ok()) return editable;
    if (to.empty()) return Status(ErrorCode::InvalidArgument, "new index name is empty");

    TableDef& td = info.value()->def;
    const int ii = find_index_index(td, from);
    if (ii < 0) return Status(ErrorCode::NotFound, "index not found: " + from);
    if (find_index_index(td, to) >= 0) {
        return Status(ErrorCode::AlreadyExists, "index already exists: " + to);
    }
    td.indexes[static_cast<std::size_t>(ii)].name = to;
    auto w = write_definition(*impl_, td);
    if (!w.ok()) return w;

    info.value()->properties.rename_index(from, to);
    auto enc = encode_property_maps(info.value()->properties);
    if (!enc.ok()) return enc.status();
    info.value()->object.lv_prop = enc.value();
    auto st = update_catalog_object(info.value()->object);
    if (!st.ok()) return st;
    invalidate_catalog();
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// Tables
// ---------------------------------------------------------------------------

Status Database::rename_table(const std::string& from, const std::string& to) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;
    if (to.empty()) return Status(ErrorCode::InvalidArgument, "new table name is empty");

    auto cat = catalog();
    if (!cat.ok()) return cat.status();
    const CatalogObject* target = nullptr;
    for (const auto& o : cat.value()) {
        if (o.is_table() && iequals(o.name, from)) { target = &o; break; }
    }
    if (target == nullptr) return Status(ErrorCode::NotFound, "table not found: " + from);
    if (target->is_system()) {
        return Status(ErrorCode::InvalidArgument,
                      "system table cannot be renamed: " + from);
    }
    for (const auto& o : cat.value()) {
        if (iequals(o.name, to)) return Status(ErrorCode::AlreadyExists, "name exists: " + to);
    }
    auto guard = guard_structural_change(*impl_, from);
    if (!guard.ok()) return guard;

    CatalogObject updated = *target;
    updated.name = to;
    auto st = update_catalog_object(updated);
    if (!st.ok()) return st;

    auto rt = table("MSysRelationships");
    if (rt.ok()) {
        auto rows = rt.value().scan_rows();
        if (rows.ok()) {
            for (const auto& r : rows.value()) {
                std::vector<Value> vals = r.values;
                bool changed = false;
                const int obj = rt.value().column_index("szObject");
                const int ref = rt.value().column_index("szReferencedObject");
                if (obj >= 0 && iequals(value_string(vals, static_cast<std::uint16_t>(obj)), from)) {
                    set_named(rt.value().def, vals, "szObject", to);
                    changed = true;
                }
                if (ref >= 0 && iequals(value_string(vals, static_cast<std::uint16_t>(ref)), from)) {
                    set_named(rt.value().def, vals, "szReferencedObject", to);
                    changed = true;
                }
                if (!changed) continue;
                auto us = rt.value().update(RowId{r.page_number, r.slot_index}, vals);
                if (!us.ok()) return us;
            }
        }
    }
    invalidate_catalog();
    return Status::Ok();
}

Status Database::drop_table(const std::string& name) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;

    auto cat = catalog();
    if (!cat.ok()) return cat.status();
    const CatalogObject* target = nullptr;
    for (const auto& o : cat.value()) {
        if (o.is_table() && iequals(o.name, name)) { target = &o; break; }
    }
    if (target == nullptr) return Status(ErrorCode::NotFound, "table not found: " + name);
    if (target->is_system()) {
        return Status(ErrorCode::InvalidArgument,
                      "system table cannot be dropped: " + name);
    }
    const CatalogObject victim = *target;

    auto rels = relationships();
    if (!rels.ok()) return rels.status();
    for (const auto& rel : rels.value()) {
        if (iequals(rel.from_table, name) || iequals(rel.to_table, name)) {
            return Status(ErrorCode::InvalidArgument,
                          "relationship '" + rel.name + "' uses table '" + name +
                              "'; drop the relationship first");
        }
    }
    auto guard = guard_structural_change(*impl_, name);
    if (!guard.ok()) return guard;

    auto info = table_info(name);
    if (!info.ok()) return info.status();
    if (!info.value().has_value()) return Status(ErrorCode::NotFound, "table not found: " + name);
    TableDef td = info.value()->def;

    std::vector<LvalPage> lvals;
    auto rows = read_all_rows(impl_, td, &lvals);
    (void)rows;

    auto st = erase_aces(impl_, victim.id);
    if (!st.ok()) return st;
    st = erase_catalog_row(impl_, victim);
    if (!st.ok()) return st;

    free_table_storage(*impl_, td, lvals);
    impl_->table_tdef_pages.erase(name);
    invalidate_catalog();
    return Status::Ok();
}

// ---------------------------------------------------------------------------
// Relationships
// ---------------------------------------------------------------------------

Status Database::create_relationship(const Relationship& relationship) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;
    if (relationship.name.empty())
        return Status(ErrorCode::InvalidArgument, "relationship name is empty");
    if (relationship.columns.empty())
        return Status(ErrorCode::InvalidArgument, "relationship has no columns");

    auto from_info = table_info(relationship.from_table);
    if (!from_info.ok()) return from_info.status();
    if (!from_info.value().has_value())
        return Status(ErrorCode::NotFound, "table not found: " + relationship.from_table);
    auto to_info = table_info(relationship.to_table);
    if (!to_info.ok()) return to_info.status();
    if (!to_info.value().has_value())
        return Status(ErrorCode::NotFound, "table not found: " + relationship.to_table);

    auto cat = catalog();
    if (!cat.ok()) return cat.status();
    for (const auto& o : cat.value()) {
        if (o.is_relationship() && iequals(o.name, relationship.name)) {
            return Status(ErrorCode::AlreadyExists, "relationship already exists: " + relationship.name);
        }
    }

    const bool ri = relationship.referential_integrity();
    if (!ri && (relationship.cascade_updates() || relationship.cascade_deletes() ||
                relationship.cascade_null_on_delete())) {
        return Status(ErrorCode::InvalidArgument,
                      "cascade flags require referential integrity");
    }

    for (const auto& rc : relationship.columns) {
        const int fc = find_column_index(from_info.value()->def, rc.from_column);
        const int tc = find_column_index(to_info.value()->def, rc.to_column);
        if (fc < 0) return Status(ErrorCode::NotFound, "column not found: " + rc.from_column);
        if (tc < 0) return Status(ErrorCode::NotFound, "column not found: " + rc.to_column);
        if (from_info.value()->def.columns[static_cast<std::size_t>(fc)].type !=
            to_info.value()->def.columns[static_cast<std::size_t>(tc)].type) {
            return Status(ErrorCode::InvalidArgument,
                          "relationship columns must have the same type");
        }
    }

    if (ri) {
        bool unique = false;
        for (const auto& idx : from_info.value()->def.indexes) {
            if (!idx.unique || idx.column_numbers.size() != relationship.columns.size()) continue;
            bool match = true;
            for (std::size_t i = 0; i < relationship.columns.size(); ++i) {
                const int fc = find_column_index(from_info.value()->def, relationship.columns[i].from_column);
                if (fc < 0 || idx.column_numbers[i] !=
                    from_info.value()->def.columns[static_cast<std::size_t>(fc)].column_number) {
                    match = false;
                    break;
                }
            }
            if (match) { unique = true; break; }
        }
        if (!unique) {
            return Status(ErrorCode::InvalidArgument,
                          "referential integrity requires a unique index on the primary columns");
        }
    }

    auto rt = table("MSysRelationships");
    if (!rt.ok()) return rt.status();
    const std::uint32_t num = static_cast<std::uint32_t>(relationship.columns.size());
    for (std::size_t i = 0; i < relationship.columns.size(); ++i) {
        std::vector<Value> vals;
        set_named(rt.value().def, vals, "szRelationship", relationship.name);
        set_named(rt.value().def, vals, "grbit", static_cast<std::int32_t>(relationship.flags));
        set_named(rt.value().def, vals, "ccolumn", static_cast<std::int32_t>(num));
        set_named(rt.value().def, vals, "icolumn", static_cast<std::int32_t>(i));
        set_named(rt.value().def, vals, "szObject", relationship.to_table);
        set_named(rt.value().def, vals, "szColumn", relationship.columns[i].to_column);
        set_named(rt.value().def, vals, "szReferencedObject", relationship.from_table);
        set_named(rt.value().def, vals, "szReferencedColumn", relationship.columns[i].from_column);
        auto ir = rt.value().insert(vals);
        if (!ir.ok()) return ir.status();
    }

    auto rels = relationships();
    if (!rels.ok()) return rels.status();
    (void)rels;

    std::int32_t parent = 0;
    std::int32_t ace_source = 0;
    Bytes owner;
    for (const auto& o : cat.value()) {
        if (o.is_relationship()) {
            parent = o.parent_id;
            owner = o.owner;
            ace_source = o.id;
            break;
        }
        if (o.is_container() && iequals(o.name, "Relationships")) {
            parent = o.id;
        }
    }
    if (parent == 0) {
        return Status(ErrorCode::InvalidArgument,
                      "catalog has no Relationships container");
    }
    if (owner.empty()) {
        for (const auto& o : cat.value()) {
            if (!o.owner.empty()) { owner = o.owner; break; }
        }
    }

    CatalogObject obj;
    const std::uint32_t synthetic = next_synthetic_id(cat.value());
    if (static_cast<std::int32_t>(synthetic) >= -1) {
        return Status(ErrorCode::DatabaseFull, "no free synthetic object id");
    }
    obj.id = static_cast<std::int32_t>(synthetic);
    obj.parent_id = parent;
    obj.name = relationship.name;
    obj.type = static_cast<std::int16_t>(CatalogType::Relationship);
    obj.flags = 0;
    obj.owner = owner;
    auto st = add_catalog_object(obj);
    if (!st.ok()) return st;
    // New relationships inherit the ACL of a sibling relationship, or of the
    // Relationships container when this is the first one.
    st = clone_aces(impl_, ace_source != 0 ? ace_source : parent, obj.id);
    if (!st.ok()) return st;
    invalidate_catalog();
    return Status::Ok();
}

Status Database::drop_relationship(const std::string& name) {
    auto rw = require_writable(*impl_, true);
    if (!rw.ok()) return rw;

    auto cat = catalog();
    if (!cat.ok()) return cat.status();
    const CatalogObject* target = nullptr;
    for (const auto& o : cat.value()) {
        if (o.is_relationship() && iequals(o.name, name)) { target = &o; break; }
    }
    if (target == nullptr) return Status(ErrorCode::NotFound, "relationship not found: " + name);
    const CatalogObject victim = *target;

    auto rt = this->table("MSysRelationships");
    if (rt.ok()) {
        auto st = erase_matching_rows(rt.value(), "szRelationship", name);
        if (!st.ok()) return st;
    }
    auto st = erase_aces(impl_, victim.id);
    if (!st.ok()) return st;
    st = erase_catalog_row(impl_, victim);
    if (!st.ok()) return st;
    invalidate_catalog();
    return Status::Ok();
}

} // namespace jet4
