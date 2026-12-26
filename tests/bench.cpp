// Phase 9 benchmark harness (script-driven, not a correctness gate).
//
//   bench scan  <file> <whole|paged>   open + streaming row counts, all tables
//   bench seek  <file>                 largest index: full walk vs full scan
//                                      vs 1000 find_first probes
//   bench write <template> <work>     bulk insert/update/erase + commit times
//
// Prints wall-clock ms and peak RSS (ru_maxrss) for each phase.
#include "jet4/database.h"
#include "jet4/index.h"
#include "jet4/table.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <sys/resource.h>

using namespace jet4;

namespace {

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now() - t0)
        .count();
}

double peak_rss_mb() {
    struct rusage ru {};
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0); // bytes
#else
    return static_cast<double>(ru.ru_maxrss) / 1024.0; // KiB
#endif
}

int mode_scan(const char* path, bool paged) {
    OpenOptions opts;
    opts.read_only = true;
    opts.paged = paged;
    auto t0 = std::chrono::steady_clock::now();
    auto db = Database::open(path, opts);
    if (!db.ok()) { std::fprintf(stderr, "open: %s\n", db.status().message().c_str()); return 1; }
    const double open_ms = ms_since(t0);
    auto tables = db.value().tables();
    if (!tables.ok()) return 1;
    std::uint64_t rows_total = 0;
    for (const auto& info : tables.value()) {
        auto t = db.value().table(info.object.name);
        if (!t.ok()) continue;
        TableCursor cur(t.value(), ScanOptions{});
        Row row;
        while (true) {
            auto n = cur.next(row);
            if (!n.ok()) { std::fprintf(stderr, "scan %s: %s\n", info.object.name.c_str(), n.status().message().c_str()); return 1; }
            if (!n.value()) break;
            ++rows_total;
        }
    }
    std::printf("SCAN mode=%s tables=%zu rows=%llu open_ms=%.1f total_ms=%.1f peak_rss_mb=%.1f\n",
                paged ? "paged" : "whole", tables.value().size(),
                static_cast<unsigned long long>(rows_total), open_ms,
                ms_since(t0), peak_rss_mb());
    return 0;
}

int mode_seek(const char* path) {
    OpenOptions opts;
    opts.read_only = true;
    opts.paged = true;
    auto db = Database::open(path, opts);
    if (!db.ok()) { std::fprintf(stderr, "open: %s\n", db.status().message().c_str()); return 1; }
    auto tables = db.value().tables();
    if (!tables.ok()) return 1;
    // Largest index by walked entry count.
    std::string best_table, best_index;
    std::uint64_t best_entries = 0;
    for (const auto& info : tables.value()) {
        for (const auto& idx : info.def.indexes) {
            auto t = db.value().table(info.object.name);
            if (!t.ok()) continue;
            auto cnt = count_index_entries(idx.root_page, t.value().read_page, info.def.tdef_page);
            if (cnt.ok() && cnt.value() > best_entries) {
                best_entries = cnt.value();
                best_table = info.object.name;
                best_index = idx.name;
            }
        }
    }
    if (best_entries == 0) { std::fprintf(stderr, "seek: no indexes found\n"); return 1; }
    auto t = db.value().table(best_table);
    if (!t.ok()) return 1;
    const IndexDef* idx_ptr = nullptr;
    for (const auto& idx : t.value().def.indexes)
        if (idx.name == best_index) idx_ptr = &idx;
    if (idx_ptr == nullptr) return 1;

    auto t0 = std::chrono::steady_clock::now();
    auto cur = t.value().index_cursor(best_index);
    if (!cur.ok()) return 1;
    Row row;
    std::uint64_t walked = 0;
    while (true) {
        auto n = cur.value().next(row);
        if (!n.ok() || !n.value()) break;
        ++walked;
    }
    const double walk_ms = ms_since(t0);

    t0 = std::chrono::steady_clock::now();
    std::uint64_t scanned = 0;
    {
        TableCursor scan(t.value(), ScanOptions{});
        while (true) {
            auto n = scan.next(row);
            if (!n.ok() || !n.value()) break;
            ++scanned;
        }
    }
    const double scan_ms = ms_since(t0);

    // Probe values: index-column values from every Nth walked row.
    std::vector<std::vector<Value>> probes;
    {
        auto cur2 = t.value().index_cursor(best_index);
        std::uint64_t i = 0;
        const std::uint64_t step = std::max<std::uint64_t>(1, walked / 1000);
        while (probes.size() < 1000) {
            auto n = cur2.value().next(row);
            if (!n.ok() || !n.value()) break;
            if (i % step == 0) {
                std::vector<Value> vals;
                for (std::uint16_t cn : idx_ptr->column_numbers)
                    vals.push_back(cn < row.values.size() ? row.values[cn] : Value{std::monostate{}});
                probes.push_back(std::move(vals));
            }
            ++i;
        }
    }
    t0 = std::chrono::steady_clock::now();
    std::uint64_t hits = 0;
    for (const auto& p : probes) {
        auto found = t.value().find_first(best_index, p);
        if (found.ok() && found.value().has_value()) ++hits;
    }
    const double probe_ms = ms_since(t0);
    std::printf("SEEK table=%s index=%s entries=%llu walk_ms=%.1f scan_ms=%.1f probes=%zu hits=%llu probe_ms=%.1f peak_rss_mb=%.1f\n",
                best_table.c_str(), best_index.c_str(),
                static_cast<unsigned long long>(best_entries), walk_ms, scan_ms,
                probes.size(), static_cast<unsigned long long>(hits), probe_ms,
                peak_rss_mb());
    return walked == best_entries ? 0 : 1;
}

ColumnDef bench_col(const std::string& name, std::uint16_t num, std::uint16_t type,
                    std::uint16_t size, std::uint8_t flags, bool fixed,
                    std::uint16_t var_idx, std::uint16_t fixed_off) {
    ColumnDef c;
    c.name = name;
    c.column_number = num;
    c.type = type;
    c.size = size;
    c.flags = flags;
    c.fixed = fixed;
    c.variable_table_index = var_idx;
    c.fixed_data_offset = fixed_off;
    c.precision_scale_or_sort = 0x409;
    return c;
}

int mode_write(const char* tmpl, const char* work) {
    auto t0 = std::chrono::steady_clock::now();
    auto created = Database::create(work, tmpl);
    if (!created.ok()) { std::fprintf(stderr, "create: %s\n", created.status().message().c_str()); return 1; }
    Database& db = created.value();
    TableDef td;
    td.name = "T_bench";
    td.max_columns = 4;
    td.num_variable_columns = 2;
    td.columns = {
        bench_col("Id", 0, 0x04, 4, 0x07, true, 0, 0),
        bench_col("Name", 1, 0x0A, 510, 0x02, false, 0, 0),
        bench_col("Val", 2, 0x04, 4, 0x03, true, 0, 4),
        bench_col("Memo", 3, 0x0C, 255, 0x02, false, 1, 0),
    };
    IndexDef ix1;
    ix1.physical_index_number = 0;
    ix1.name = "IX_Id";
    ix1.column_numbers = {0};
    ix1.descending = {false};
    ix1.num_columns = 1;
    ix1.unique = true;
    ix1.primary_key = true;
    IndexDef ix2;
    ix2.physical_index_number = 1;
    ix2.name = "IX_Name";
    ix2.column_numbers = {1};
    ix2.descending = {false};
    ix2.num_columns = 1;
    td.indexes = {ix1, ix2};
    auto tx = db.begin();
    if (!tx.ok()) return 1;
    auto ct = db.create_table(td);
    if (!ct.ok()) { std::fprintf(stderr, "create_table: %s\n", ct.status().message().c_str()); return 1; }
    Table& table = ct.value();
    const int id_ci = table.column_index("Id");
    const int name_ci = table.column_index("Name");
    const int val_ci = table.column_index("Val");
    const int memo_ci = table.column_index("Memo");

    constexpr std::int32_t kInsert = 50000;
    auto tint = std::chrono::steady_clock::now();
    for (std::int32_t i = 0; i < kInsert; ++i) {
        std::vector<Value> vals(4, std::monostate{});
        vals[static_cast<std::size_t>(id_ci)] = Value{std::monostate{}}; // autonumber
        vals[static_cast<std::size_t>(name_ci)] = Value{std::string("name-") + std::to_string(i % 10000)};
        vals[static_cast<std::size_t>(val_ci)] = Value{i};
        vals[static_cast<std::size_t>(memo_ci)] = Value{std::string(200, 'm')};
        auto st = table.insert(vals);
        if (!st.ok()) { std::fprintf(stderr, "insert %d: %s\n", i, st.status().message().c_str()); return 1; }
        if ((i + 1) % 10000 == 0) {
            std::printf("inserted %d elapsed_ms=%.1f\n", i + 1, ms_since(tint));
            std::fflush(stdout);
        }
    }
    const double insert_ms = ms_since(tint);
    auto tcommit = std::chrono::steady_clock::now();
    auto com = tx.value().commit();
    if (!com.ok()) { std::fprintf(stderr, "commit: %s\n", com.message().c_str()); return 1; }
    const double commit_ms = ms_since(tcommit);

    // Update first 10000 rows (indexed Name changes -> index maintenance).
    auto tx2 = db.begin();
    if (!tx2.ok()) return 1;
    auto tupd = std::chrono::steady_clock::now();
    {
        auto t2 = db.table("T_bench");
        auto rows = t2.value().scan_rows();
        if (!rows.ok()) return 1;
        int done = 0;
        for (const auto& r : rows.value()) {
            if (done >= 10000) break;
            std::vector<Value> vals = r.values;
            vals[static_cast<std::size_t>(name_ci)] = Value{std::string("upd-") + std::to_string(done)};
            auto st = t2.value().update(RowId{r.page_number, r.slot_index}, vals);
            if (!st.ok()) { std::fprintf(stderr, "update %d: %s\n", done, st.message().c_str()); return 1; }
            ++done;
        }
    }
    const double update_ms = ms_since(tupd);
    auto com2 = tx2.value().commit();
    if (!com2.ok()) { std::fprintf(stderr, "commit2: %s\n", com2.message().c_str()); return 1; }

    std::printf("WRITE rows=%d insert_ms=%.1f commit_ms=%.1f update10k_ms=%.1f total_ms=%.1f peak_rss_mb=%.1f\n",
                kInsert, insert_ms, commit_ms, update_ms, ms_since(t0), peak_rss_mb());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s scan <file> <whole|paged> | seek <file> | write <template> <work>\n", argv[0]);
        return 2;
    }
    const std::string mode = argv[1];
    if (mode == "scan" && argc == 4) return mode_scan(argv[2], std::strcmp(argv[3], "paged") == 0);
    if (mode == "seek" && argc == 3) return mode_seek(argv[2]);
    if (mode == "write" && argc == 4) return mode_write(argv[2], argv[3]);
    std::fprintf(stderr, "usage: %s scan <file> <whole|paged> | seek <file> | write <template> <work>\n", argv[0]);
    return 2;
}
