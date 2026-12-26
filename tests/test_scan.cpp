// Phase 1 scan API proof.
//
// Exercises the read path that replaces libmdb: streaming TableCursor vs the
// materialising Table::scan, RowView accessors, deleted-slot diagnostics,
// paged read-only connections, stale-usage-map salvage, corrupt-row isolation
// and write rejection.  Synthetic databases are built from the reference file
// passed on the command line, so the test needs no Java/oracle tooling.
#include "jet4/database.h"
#include "jet4/endian.h"
#include "jet4/row.h"
#include "jet4/status.h"
#include "jet4/table.h"
#include "jet4/tdef.h"
#include "jet4/types.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace jet4;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++g_failures;
}

bool copy_file(const std::string& src, const std::string& dst) {
    std::ifstream in(src, std::ios::binary);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!in || !out) return false;
    out << in.rdbuf();
    return static_cast<bool>(out);
}

bool read_file(const std::string& path, std::vector<std::uint8_t>& bytes) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamoff size = in.tellg();
    if (size < 0) return false;
    bytes.resize(static_cast<std::size_t>(size));
    in.seekg(0);
    if (size > 0) in.read(reinterpret_cast<char*>(bytes.data()), size);
    return static_cast<bool>(in);
}

bool write_file(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    if (!bytes.empty())
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

long long as_int(const Value& v) {
    if (const auto* p = std::get_if<bool>(&v)) return *p ? 1 : 0;
    if (const auto* p = std::get_if<std::uint8_t>(&v)) return *p;
    if (const auto* p = std::get_if<std::int16_t>(&v)) return *p;
    if (const auto* p = std::get_if<std::int32_t>(&v)) return *p;
    if (const auto* p = std::get_if<std::int64_t>(&v)) return *p;
    return 0;
}

bool as_text(const Value& v, std::string& out) {
    if (const auto* p = std::get_if<std::string>(&v)) {
        out = *p;
        return true;
    }
    return false;
}

// Same user-table rule as the Phase 0 dump: MSysObjects rows whose ParentId is
// the "Tables" container, Type == 1, and no system-object flags.
std::vector<std::string> user_tables(Database& db) {
    std::vector<std::string> names;
    auto cat = db.table("MSysObjects");
    if (!cat.ok()) return names;
    auto rows = cat.value().scan_rows();
    if (!rows.ok()) return names;
    const int c_id = cat.value().column_index("Id");
    const int c_parent = cat.value().column_index("ParentId");
    const int c_name = cat.value().column_index("Name");
    const int c_type = cat.value().column_index("Type");
    const int c_flags = cat.value().column_index("Flags");
    if (c_id < 0 || c_parent < 0 || c_name < 0 || c_type < 0 || c_flags < 0)
        return names;

    long long parent_id = -1;
    for (const auto& r : rows.value()) {
        std::string name;
        if (static_cast<std::size_t>(c_name) >= r.values.size()) continue;
        if (as_text(r.values[static_cast<std::size_t>(c_name)], name) && name == "Tables") {
            parent_id = as_int(r.values[static_cast<std::size_t>(c_id)]);
            break;
        }
    }
    if (parent_id < 0) return names;

    constexpr long long kSystemFlags = 0x80000002LL;
    for (const auto& r : rows.value()) {
        if (static_cast<std::size_t>(c_name) >= r.values.size()) continue;
        if (static_cast<std::size_t>(c_type) >= r.values.size()) continue;
        if (static_cast<std::size_t>(c_parent) >= r.values.size()) continue;
        if (static_cast<std::size_t>(c_flags) >= r.values.size()) continue;
        if (as_int(r.values[static_cast<std::size_t>(c_type)]) != 1) continue;
        if (as_int(r.values[static_cast<std::size_t>(c_parent)]) != parent_id) continue;
        if (as_int(r.values[static_cast<std::size_t>(c_flags)]) & kSystemFlags) continue;
        std::string name;
        if (as_text(r.values[static_cast<std::size_t>(c_name)], name) && !name.empty())
            names.push_back(name);
    }
    return names;
}

bool same_value(const Value& a, const Value& b) {
    if (a.index() != b.index()) return false;
    if (const auto* p = std::get_if<bool>(&a)) return *p == std::get<bool>(b);
    if (const auto* p = std::get_if<std::uint8_t>(&a)) return *p == std::get<std::uint8_t>(b);
    if (const auto* p = std::get_if<std::int16_t>(&a)) return *p == std::get<std::int16_t>(b);
    if (const auto* p = std::get_if<std::int32_t>(&a)) return *p == std::get<std::int32_t>(b);
    if (const auto* p = std::get_if<std::int64_t>(&a)) return *p == std::get<std::int64_t>(b);
    if (const auto* p = std::get_if<Money>(&a)) return p->scaled == std::get<Money>(b).scaled;
    if (const auto* p = std::get_if<Numeric>(&a)) return numeric_equal(*p, std::get<Numeric>(b));
    if (const auto* p = std::get_if<float>(&a)) return *p == std::get<float>(b);
    if (const auto* p = std::get_if<double>(&a)) return *p == std::get<double>(b);
    if (const auto* p = std::get_if<std::vector<std::uint8_t>>(&a))
        return *p == std::get<std::vector<std::uint8_t>>(b);
    if (const auto* p = std::get_if<std::string>(&a)) return *p == std::get<std::string>(b);
    if (const auto* p = std::get_if<Guid>(&a))
        return std::memcmp(p->b, std::get<Guid>(b).b, sizeof(p->b)) == 0;
    if (const auto* p = std::get_if<DateTime>(&a))
        return p->ole == std::get<DateTime>(b).ole;
    if (const auto* p = std::get_if<ExtDateTime>(&a)) {
        const auto& o = std::get<ExtDateTime>(b);
        return p->days == o.days && p->seconds == o.seconds && p->nanos == o.nanos;
    }
    return true; // monostate
}

bool same_values(const std::vector<Value>& a, const std::vector<Value>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (!same_value(a[i], b[i])) return false;
    return true;
}

bool same_rows(const std::vector<Row>& a, const std::vector<Row>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].page_number != b[i].page_number) return false;
        if (a[i].slot_index != b[i].slot_index) return false;
        if (a[i].deleted != b[i].deleted) return false;
        if (!same_values(a[i].values, b[i].values)) return false;
    }
    return true;
}

TableDef make_scan_table_def() {
    TableDef td;
    td.name = "ScanTest";
    td.max_columns = 2;
    td.num_variable_columns = 1;
    td.row_count = 0;

    ColumnDef id;
    id.name = "Id";
    id.column_number = 0;
    id.column_id = 0;
    id.type = 0x04; // LONG
    id.size = 4;
    id.flags = 0x03;
    id.fixed_data_offset = 0;
    id.variable_table_index = 0;

    ColumnDef name;
    name.name = "Name";
    name.column_number = 1;
    name.column_id = 1;
    name.type = 0x0A; // TEXT
    name.size = 100;
    name.flags = 0x02;
    name.fixed_data_offset = 0;
    name.variable_table_index = 0;

    td.columns.push_back(id);
    td.columns.push_back(name);
    return td;
}

// Build a small synthetic database from the reference template.
bool build_scan_db(const std::string& template_path, const std::string& path,
                   bool with_index) {
    auto db = Database::create(path, template_path);
    if (!db.ok()) {
        std::fprintf(stderr, "create %s: %s\n", path.c_str(),
                     db.status().message().c_str());
        return false;
    }
    TableDef td = make_scan_table_def();
    auto ct = db.value().create_table(td);
    if (!ct.ok()) {
        std::fprintf(stderr, "create_table: %s\n", ct.status().message().c_str());
        return false;
    }
    auto com = db.value().commit();
    if (!com.ok()) {
        std::fprintf(stderr, "commit schema: %s\n", com.message().c_str());
        return false;
    }

    auto wdb = Database::open(path);
    if (!wdb.ok()) return false;
    auto tx = wdb.value().begin();
    if (!tx.ok()) return false;
    auto t = wdb.value().table("ScanTest");
    if (!t.ok()) return false;
    const std::vector<std::vector<Value>> rows = {
        {std::int32_t{1}, std::string("alpha")},
        {std::int32_t{2}, std::string("bravo")},
        {std::int32_t{3}, std::string("charlie")},
    };
    for (const auto& r : rows) {
        auto ir = t.value().insert(r);
        if (!ir.ok()) {
            std::fprintf(stderr, "insert: %s\n", ir.status().message().c_str());
            tx.value().rollback();
            return false;
        }
    }
    auto tc = tx.value().commit();
    if (!tc.ok()) {
        std::fprintf(stderr, "commit rows: %s\n", tc.message().c_str());
        return false;
    }
    (void)with_index;
    return true;
}

// Overwrite a live slot's start offset so decoding fails.  Row 0 is the first
// physical row, so its end is the end of the page.
bool corrupt_slot(const std::string& path, std::uint32_t page, std::uint16_t slot,
                  std::uint16_t new_start) {
    std::vector<std::uint8_t> bytes;
    if (!read_file(path, bytes)) return false;
    const std::size_t off = static_cast<std::size_t>(page) * PAGE_SIZE;
    if (off + 14 + 2 * (slot + 1u) > bytes.size()) return false;
    write_u16_le(bytes.data() + off + 14 + 2 * slot, new_start);
    return write_file(path, bytes);
}

// Zero the body of a table's owned usage-map row, making the map stale.  The
// cursor has to fall back to a linear file scan to find the table's pages.
bool stale_owned_map(const std::string& path, std::uint32_t map_page,
                     std::uint8_t map_row) {
    std::vector<std::uint8_t> bytes;
    if (!read_file(path, bytes)) return false;
    const std::size_t off = static_cast<std::size_t>(map_page) * PAGE_SIZE;
    if (off + PAGE_SIZE > bytes.size()) return false;
    const std::uint16_t raw = read_u16_le(bytes.data() + off + 14 + 2 * map_row);
    const std::uint16_t start = raw & 0x1FFF;
    const std::uint16_t end = (map_row == 0)
        ? static_cast<std::uint16_t>(PAGE_SIZE)
        : static_cast<std::uint16_t>(
              read_u16_le(bytes.data() + off + 14 + 2 * (map_row - 1)) & 0x1FFF);
    if (start >= end || end > PAGE_SIZE) return false;
    std::memset(bytes.data() + off + start, 0, end - start);
    return write_file(path, bytes);
}

bool set_tdef_row_count(const std::string& path, std::uint32_t tdef_page,
                        std::uint32_t row_count) {
    std::vector<std::uint8_t> bytes;
    if (!read_file(path, bytes)) return false;
    const std::size_t off = static_cast<std::size_t>(tdef_page) * PAGE_SIZE;
    if (off + 20 > bytes.size()) return false;
    write_u32_le(bytes.data() + off + 16, row_count);
    return write_file(path, bytes);
}

// Rewrite a normal row as an overflow pointer + appended target data page.
// Jackcess refuses to author >4060-byte rows, so this mirrors the Java
// MakeFixtures layout to prove chain following without the oracle.
bool make_overflow(const std::string& path, std::uint32_t tdef_page,
                   std::uint32_t src_page, std::uint16_t src_slot) {
    std::vector<std::uint8_t> bytes;
    if (!read_file(path, bytes)) return false;
    if (bytes.size() % PAGE_SIZE != 0) return false;
    const std::uint32_t page_count =
        static_cast<std::uint32_t>(bytes.size() / PAGE_SIZE);
    const std::size_t src = static_cast<std::size_t>(src_page) * PAGE_SIZE;
    if (src + PAGE_SIZE > bytes.size()) return false;

    const std::uint16_t raw = read_u16_le(bytes.data() + src + 14 + 2 * src_slot);
    if (raw & Page::DELETED_ROW_MASK) return false;
    const std::uint16_t start = raw & 0x1FFF;
    if (start >= PAGE_SIZE) return false;
    const std::size_t len = PAGE_SIZE - start;

    const std::uint32_t dst_page = page_count;
    const std::size_t dst = bytes.size();
    bytes.resize(bytes.size() + PAGE_SIZE, 0);

    std::uint8_t* d = bytes.data() + dst;
    d[0] = 0x01;
    d[1] = 0x01;
    write_u16_le(d + 2, static_cast<std::uint16_t>(PAGE_SIZE - len - 16));
    write_u32_le(d + 4, tdef_page);
    write_u16_le(d + 12, 1);
    const std::uint16_t dst_start = static_cast<std::uint16_t>(PAGE_SIZE - len);
    write_u16_le(d + 14, dst_start);
    std::memcpy(d + dst_start, bytes.data() + src + start, len);

    std::uint8_t* s = bytes.data() + src;
    s[start] = 0; // target row 0
    write_u24_le(s + start + 1, dst_page);
    write_u16_le(s + 14 + 2 * src_slot,
                 static_cast<std::uint16_t>(start | Page::OVERFLOW_ROW_MASK));
    write_u16_le(s + 2, static_cast<std::uint16_t>(start - (14 + 2 * read_u16_le(s + 12))));
    return write_file(path, bytes);
}

void scan_reference_file(const std::string& src) {
    OpenOptions opts;
    opts.read_only = true;
    auto db = Database::open(src, opts);
    check(db.ok(), "open reference read-only");
    if (!db.ok()) return;
    check(db.value().read_only(), "reference connection is read-only");
    check(!db.value().paged(), "whole-file mode is not paged");
    check(db.value().page_count() > 2, "reference page count is populated");

    const auto names = user_tables(db.value());
    check(!names.empty(), "reference has user tables");

    std::size_t total_rows = 0;
    std::size_t tables_with_rows = 0;
    for (const auto& name : names) {
        auto t = db.value().table(name);
        if (!t.ok()) {
            check(false, "open table " + name + ": " + t.status().message());
            continue;
        }
        ScanReport rep;
        auto rows = t.value().scan(ScanOptions{}, &rep);
        if (!rows.ok()) {
            check(false, "scan table " + name + ": " + rows.status().message());
            continue;
        }
        check(rep.live_rows == rows.value().size(), name + ": live_rows == scan size");
        total_rows += rep.live_rows;
        if (rep.live_rows != 0) ++tables_with_rows;

        // Streaming cursor must return exactly the materialised rows.
        TableCursor cur = t.value().cursor(ScanOptions{});
        std::vector<Row> streamed;
        Row row;
        while (true) {
            auto n = cur.next(row);
            if (!n.ok()) {
                check(false, "cursor " + name + ": " + n.status().message());
                break;
            }
            if (!n.value()) break;
            streamed.push_back(row);
        }
        check(same_rows(rows.value(), streamed), name + ": cursor == scan");
        check(cur.report().live_rows == rep.live_rows, name + ": cursor live_rows");
        check(cur.report().deleted_rows == rep.deleted_rows, name + ": cursor deleted_rows");

        // RowView lookup must agree with the dense value vector.
        for (const auto& r : rows.value()) {
            RowView view = t.value().view(r);
            for (std::size_t c = 0; c < t.value().def.columns.size(); ++c) {
                const ColumnDef& col = t.value().def.columns[c];
                const std::size_t cn = static_cast<std::size_t>(col.column_number);
                if (cn >= r.values.size()) continue;
                check(same_value(view.value(cn), r.values[cn]),
                      name + ": RowView.value(" + std::to_string(cn) + ")");
                if (!col.name.empty() &&
                    t.value().column_index(col.name) == static_cast<int>(col.column_number)) {
                    const Value* found = view.find(col.name);
                    check(found && same_value(*found, r.values[cn]),
                          name + ": RowView.find(" + col.name + ")");
                }
            }
            const Value* missing = view.find("__jet4_no_such_column__");
            check(missing == nullptr, name + ": unknown RowView.find returns null");
            check(std::holds_alternative<std::monostate>(
                      view.value(t.value().def.columns.size() + 64)),
                  name + ": out-of-range RowView is null");
        }
    }
    check(tables_with_rows > 0, "reference scan found rows");
    check(total_rows > 0, "reference scan row total > 0");
    std::printf("scan: %zu tables, %zu live rows\n", names.size(), total_rows);

    // Paged read-only mode must produce the same values as whole-file mode.
    OpenOptions paged;
    paged.read_only = true;
    paged.paged = true;
    paged.cache_pages = 64;
    auto pdb = Database::open(src, paged);
    check(pdb.ok(), "open reference paged read-only");
    if (pdb.ok()) {
        check(pdb.value().paged(), "paged connection reports paged()");
        std::size_t compared = 0;
        for (const auto& name : names) {
            if (compared >= 8) break;
            auto wt = db.value().table(name);
            auto pt = pdb.value().table(name);
            if (!wt.ok() || !pt.ok()) {
                check(false, "paged open table " + name);
                continue;
            }
            ScanReport wrep, prep;
            auto wrows = wt.value().scan(ScanOptions{}, &wrep);
            auto prows = pt.value().scan(ScanOptions{}, &prep);
            check(wrows.ok() && prows.ok(), "scan " + name + " in both modes");
            if (!wrows.ok() || !prows.ok()) continue;
            ++compared;
            if (wrep.live_rows == 0) continue;
            check(same_rows(wrows.value(), prows.value()),
                  name + ": paged rows == whole-file rows");
            check(wrep.live_rows == prep.live_rows,
                  name + ": paged live_rows == whole-file live_rows");
        }
        check(compared > 0, "paged mode compared at least one table");
    }

    // Writers must not be able to enable paged mode.
    OpenOptions bad;
    bad.read_only = false;
    bad.paged = true;
    auto bad_db = Database::open(src, bad);
    check(!bad_db.ok(), "paged mode without read_only is rejected");
    if (!bad_db.ok())
        check(bad_db.status().code() == ErrorCode::InvalidArgument,
              "paged+write rejection is InvalidArgument");
}

void check_writes_and_rows(const std::string& src, const std::string& dir) {
    const std::string path = dir + "/scan.mdb";
    check(build_scan_db(src, path, false), "build ScanTest fixture");
    if (g_failures != 0) return;

    OpenOptions ro;
    ro.read_only = true;
    auto db = Database::open(path, ro);
    check(db.ok(), "open ScanTest read-only");

    // Write rejection: a read-only connection cannot start a transaction.
    auto tx = db.value().begin();
    check(!tx.ok(), "read-only begin() is rejected");
    if (!tx.ok())
        check(tx.status().code() == ErrorCode::ReadOnly,
              "read-only begin() returns ReadOnly");

    auto t = db.value().table("ScanTest");
    check(t.ok(), "open ScanTest");
    if (!t.ok()) return;

    ScanReport rep;
    auto rows = t.value().scan(ScanOptions{}, &rep);
    check(rows.ok() && rows.value().size() == 3, "ScanTest has 3 rows");
    check(rep.live_rows == 3 && rep.deleted_rows == 0, "ScanTest report is clean");
    if (!rows.ok() || rows.value().size() != 3) return;
    check(as_int(rows.value()[0].values[0]) == 1, "first row Id");
    std::string text;
    check(as_text(rows.value()[0].values[1], text) && text == "alpha", "first row Name");
    check(t.value().view(rows.value()[1]).is_null("__nope__"), "RowView null for unknown");
    check(!t.value().view(rows.value()[1]).is_null("Name"), "RowView Name is not null");

    // Deleted rows: erase Id=2 and prove the live scan skips it while the
    // diagnostic scan can still recover it.
    {
        auto wdb = Database::open(path);
        check(wdb.ok(), "reopen ScanTest writable");
        if (!wdb.ok()) return;
        auto wtx = wdb.value().begin();
        auto wt = wdb.value().table("ScanTest");
        check(wtx.ok() && wt.ok(), "writable table + transaction");
        if (!wtx.ok() || !wt.ok()) return;
        auto wrows = wt.value().scan_rows();
        check(wrows.ok(), "scan before erase");
        if (!wrows.ok()) return;
        bool erased = false;
        for (const auto& r : wrows.value()) {
            if (as_int(r.values[0]) == 2) {
                auto st = wt.value().erase(RowId{r.page_number, r.slot_index});
                check(st.ok(), "erase row 2");
                erased = st.ok();
                break;
            }
        }
        check(erased, "found row 2 to erase");
        auto com = wtx.value().commit();
        check(com.ok(), "commit erase");
        if (!com.ok()) return;
    }

    {
        auto rdb = Database::open(path, ro);
        if (!rdb.ok()) {
            check(false, "reopen after erase");
            return;
        }
        auto rt = rdb.value().table("ScanTest");
        ScanReport live_rep;
        auto live = rt.value().scan(ScanOptions{}, &live_rep);
        check(live.ok() && live.value().size() == 2, "deleted row excluded from live scan");
        check(live_rep.live_rows == 2, "live_rows after erase");
        check(live_rep.deleted_rows >= 1, "deleted_rows after erase");
        if (live.ok()) {
            check(as_int(live.value()[0].values[0]) == 1, "remaining row 1");
            check(as_int(live.value()[1].values[0]) == 3, "remaining row 3");
        }

        ScanReport del_rep;
        auto del = rt.value().scan_deleted_rows(&del_rep);
        check(del.ok(), "scan_deleted_rows");
        if (del.ok()) {
            check(del.value().size() == 1, "one deleted row recovered");
            if (del.value().size() == 1) {
                check(del.value()[0].deleted, "recovered row is marked deleted");
                check(as_int(del.value()[0].values[0]) == 2, "recovered row Id");
            }
        }
        check(del_rep.live_rows == 2, "deleted-scan still decodes live rows");
    }

    // Corrupt-row diagnostics: a bad slot must be counted and isolated, not
    // abort the scan or silently drop the healthy rows.
    const std::string corrupt = dir + "/scan-corrupt.mdb";
    check(copy_file(path, corrupt), "copy corrupt fixture");
    {
        auto rdb = Database::open(path, ro);
        auto rt = rdb.ok() ? rdb.value().table("ScanTest") : Result<Table>(Status(ErrorCode::NotFound, "no table"));
        if (rt.ok()) {
            auto rows2 = rt.value().scan_rows();
            if (rows2.ok() && !rows2.value().empty()) {
                const Row& first = rows2.value()[0];
                check(corrupt_slot(corrupt, first.page_number, first.slot_index, 0x1FFF),
                      "corrupt one row slot");
            }
        }
    }
    {
        auto rdb = Database::open(corrupt, ro);
        check(rdb.ok(), "open corrupt fixture");
        if (rdb.ok()) {
            auto rt = rdb.value().table("ScanTest");
            ScanReport rep2;
            auto rows2 = rt.ok() ? rt.value().scan(ScanOptions{}, &rep2)
                                 : Result<std::vector<Row>>(Status(ErrorCode::NotFound, "no table"));
            check(rows2.ok(), "corrupt scan completes");
            if (rows2.ok()) {
                check(rows2.value().size() == 1, "corrupt slot isolated, healthy row kept");
                check(rep2.invalid_slots >= 1, "corrupt slot counted as invalid");
                check(rep2.first_error.has_value(), "corrupt slot records first_error");
                if (rep2.first_error)
                    check(rep2.first_error->context().page != 0, "first_error has page context");
            }
        }
    }

    // Stale usage map: zero the owned map and prove linear salvage recovers
    // the same live rows (and that disabling salvage really is what hides them).
    const std::string salvage = dir + "/scan-salvage.mdb";
    check(copy_file(path, salvage), "copy salvage fixture");
    std::uint32_t owned_page = 0;
    std::uint8_t owned_row = 0;
    std::uint32_t scan_tdef = 0;
    bool have_map = false;
    {
        auto wdb = Database::open(salvage);
        if (wdb.ok()) {
            auto wt = wdb.value().table("ScanTest");
            if (wt.ok()) {
                owned_page = wt.value().def.owned_page;
                owned_row = wt.value().def.owned_row;
                scan_tdef = wt.value().def.tdef_page;
                have_map = owned_page != 0;
            }
        }
    }
    check(have_map, "ScanTest has an owned usage map");
    if (have_map)
        check(stale_owned_map(salvage, owned_page, owned_row), "zero owned usage map");

    {
        OpenOptions ps;
        ps.read_only = true;
        ps.paged = true;
        ps.cache_pages = 8;
        auto rdb = Database::open(salvage, ps);
        check(rdb.ok(), "open salvage fixture paged");
        if (rdb.ok()) {
            auto rt = rdb.value().table("ScanTest");
            ScanReport rep3;
            auto rows3 = rt.ok() ? rt.value().scan(ScanOptions{}, &rep3)
                                 : Result<std::vector<Row>>(Status(ErrorCode::NotFound, "no table"));
            check(rows3.ok() && rows3.value().size() == 2,
                  "salvage recovers both live rows");
            check(rep3.salvage_pages >= 1, "salvage_pages counted");

            ScanOptions no_salvage;
            no_salvage.salvage_stale_maps = false;
            ScanReport rep4;
            auto rows4 = rt.ok() ? rt.value().scan(no_salvage, &rep4)
                                 : Result<std::vector<Row>>(Status(ErrorCode::NotFound, "no table"));
            check(rows4.ok() && rows4.value().empty(),
                  "stale map hides rows when salvage is disabled");
            check(rep4.salvage_pages == 0, "no salvage when disabled");
        }
    }

    // Ghost pages: an empty TDEF (row count 0) can still have old matching data
    // pages, exactly like Jet's detached Temp tables.  With the owned map gone
    // the old code would happily resurrect them; the row-count guard must not.
    const std::string ghost = dir + "/scan-ghost.mdb";
    check(copy_file(path, ghost), "copy ghost fixture");
    if (have_map && scan_tdef != 0) {
        check(stale_owned_map(ghost, owned_page, owned_row), "ghost: zero owned map");
        check(set_tdef_row_count(ghost, scan_tdef, 0), "ghost: set TDEF row count 0");
        OpenOptions gs;
        gs.read_only = true;
        gs.paged = true;
        gs.cache_pages = 8;
        auto gdb = Database::open(ghost, gs);
        check(gdb.ok(), "open ghost fixture");
        if (gdb.ok()) {
            auto gt = gdb.value().table("ScanTest");
            ScanReport grep;
            auto grows = gt.ok() ? gt.value().scan(ScanOptions{}, &grep)
                                 : Result<std::vector<Row>>(Status(ErrorCode::NotFound, "no table"));
            check(grows.ok() && grows.value().empty(),
                  "empty TDEF does not salvage detached ghost rows");
            check(grep.salvage_pages == 0, "ghost scan reports no salvage");
        }
    }

    // Overflow chain: rewrite a row body as a 0x4000 pointer into an appended
    // target page.  The cursor must reassemble it and report the hop.
    const std::string overflow = dir + "/scan-overflow.mdb";
    {
        auto db2 = Database::create(overflow, src);
        check(db2.ok(), "create overflow fixture");
        if (!db2.ok()) return;
        TableDef td;
        td.name = "Overflow";
        td.max_columns = 2;
        td.num_variable_columns = 1;
        ColumnDef id;
        id.name = "Id";
        id.column_number = 0;
        id.column_id = 0;
        id.type = 0x04;
        id.size = 4;
        id.flags = 0x03;
        ColumnDef text;
        text.name = "Text";
        text.column_number = 1;
        text.column_id = 1;
        text.type = 0x0A;
        text.size = 100;
        text.flags = 0x02;
        td.columns.push_back(id);
        td.columns.push_back(text);
        auto ct = db2.value().create_table(td);
        check(ct.ok(), "create Overflow table");
        if (!ct.ok()) return;
        check(db2.value().commit().ok(), "commit Overflow schema");

        auto wdb = Database::open(overflow);
        if (!wdb.ok()) {
            check(false, "open Overflow writable");
            return;
        }
        auto wtx = wdb.value().begin();
        auto wt = wdb.value().table("Overflow");
        check(wtx.ok() && wt.ok(), "Overflow writable handles");
        if (!wtx.ok() || !wt.ok()) return;
        check(wt.value().insert({std::int32_t{1}, std::string("overflow-row")}).ok(),
              "insert wide row");
        check(wt.value().insert({std::int32_t{2}, std::string("short")}).ok(),
              "insert narrow row");
        check(wtx.value().commit().ok(), "commit Overflow rows");

        auto rdb = Database::open(overflow, ro);
        std::uint32_t tdef_page = 0;
        std::uint32_t data_page = 0;
        std::uint16_t data_slot = 0;
        if (rdb.ok()) {
            auto rt = rdb.value().table("Overflow");
            auto rows = rt.ok() ? rt.value().scan_rows()
                                : Result<std::vector<Row>>(Status(ErrorCode::NotFound, "no table"));
            if (rows.ok() && !rows.value().empty()) {
                tdef_page = rt.value().def.tdef_page;
                data_page = rows.value()[0].page_number;
                data_slot = rows.value()[0].slot_index;
            }
        }
        check(tdef_page != 0, "Overflow tdef page");
        if (tdef_page == 0) return;
        check(make_overflow(overflow, tdef_page, data_page, data_slot),
              "rewrite row as overflow pointer");

        auto odb = Database::open(overflow, ro);
        check(odb.ok(), "open overflow fixture read-only");
        if (odb.ok()) {
            auto ot = odb.value().table("Overflow");
            ScanReport orep;
            auto orows = ot.ok() ? ot.value().scan(ScanOptions{}, &orep)
                                 : Result<std::vector<Row>>(Status(ErrorCode::NotFound, "no table"));
            check(orows.ok(), "overflow scan completes");
            if (orows.ok()) {
                check(orows.value().size() == 2, "overflow table has 2 live rows");
                check(orep.overflow_followed >= 1, "overflow chain was followed");
                check(orep.overflow_broken == 0 && orep.decode_failed == 0,
                      "overflow decode is clean");
                std::string wide;
                if (orows.value().size() == 2) {
                    check(as_int(orows.value()[0].values[0]) == 1, "overflow row Id");
                    check(as_text(orows.value()[0].values[1], wide) &&
                              wide == "overflow-row",
                          "overflow row text reassembled");
                    check(as_int(orows.value()[1].values[0]) == 2, "narrow row Id");
                }
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <reference.mdb> <outdir>\n", argv[0]);
        return 2;
    }
    scan_reference_file(argv[1]);
    check_writes_and_rows(argv[1], argv[2]);
    if (g_failures != 0) {
        std::fprintf(stderr, "jet4.scan: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("jet4.scan: ok\n");
    return 0;
}
