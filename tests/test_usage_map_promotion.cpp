// Regression test: inline->reference usage-map promotion must not lose
// owned pages when appending the bitmap page reallocates the pages
// vector (dangling Page& in usage_map_set).  Reproduced via export of a
// table whose template map is inline (64-byte bitmap covering pages
// 0..511) after the file had already grown past that range: the first
// allocated data page vanished from the owned map and its rows became
// invisible to scans while TDEF row_count still counted them.
//
// The pages vector is shrunk to exact capacity first, so the promotion
// append is guaranteed to reallocate.

#include "jet4/database.h"
#include "jet4/table.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace jet4;

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <template.mdb> <out.mdb>\n", argv[0]);
        return 2;
    }
    {
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(argv[2]).parent_path(), ec);
    }
    auto created = Database::create(argv[2], argv[1]);
    if (!created.ok()) {
        std::fprintf(stderr, "create: %s\n", created.status().message().c_str());
        return 1;
    }
    Database& db = created.value();
    auto tx = db.begin();
    if (!tx.ok()) return 1;
    auto tt = db.table("BrokerageVouchers");
    if (!tt.ok()) {
        std::fprintf(stderr, "table: %s\n", tt.status().message().c_str());
        return 1;
    }
    Table& t = tt.value();

    // Grow the file well past the inline bitmap range (pages 0..511),
    // then force capacity == size so the promotion append reallocates.
    {
        auto& pages = db.pages();
        const std::size_t base = pages.size();
        for (std::size_t i = 0; i < 2000; ++i) {
            Page p;
            p.number = static_cast<std::uint32_t>(pages.size());
            pages.push_back(p);
        }
        pages.shrink_to_fit();
        assert(pages.capacity() == pages.size());
        (void)base;
    }

    for (int i = 1; i <= 30; ++i) {
        std::vector<Value> vals(t.def.columns.size(), Value{std::monostate{}});
        auto setv = [&](const char* n, Value v) {
            for (const auto& c : t.def.columns)
                if (c.name == n) vals[c.column_number] = std::move(v);
        };
        setv("VoucherDate", Value{DateTime{45300.0}});
        setv("VoucherNumber", Value{static_cast<double>(i)});
        setv("TransType", Value{std::string("Purc")});
        setv("InvoiceNo", Value{std::string("INV-1")});
        setv("PartyCode", Value{std::int32_t(1)});
        setv("ItemWeight", Value{100.0});
        setv("Narration", Value{std::string(200, 'x')});
        auto r = t.insert(vals);
        if (!r.ok()) {
            std::fprintf(stderr, "insert %d: %s\n", i, r.status().message().c_str());
            return 1;
        }
    }

    auto rows = t.scan_rows();
    if (!rows.ok() || rows.value().size() != 30) {
        std::fprintf(stderr, "FAIL: scanned %zu rows, expected 30 (tdef=%u)\n",
                     rows.ok() ? rows.value().size() : 0, t.def.row_count);
        return 1;
    }
    auto com = tx.value().commit();
    if (!com.ok()) {
        std::fprintf(stderr, "commit: %s\n", com.message().c_str());
        return 1;
    }

    auto reopened = Database::open(argv[2]);
    if (!reopened.ok()) return 1;
    auto t2 = reopened.value().table("BrokerageVouchers");
    if (!t2.ok()) return 1;
    auto rows2 = t2.value().scan_rows();
    if (!rows2.ok() || rows2.value().size() != 30) {
        std::fprintf(stderr, "FAIL after reopen: scanned %zu, expected 30\n",
                     rows2.ok() ? rows2.value().size() : 0);
        return 1;
    }
    std::printf("usage-map promotion survives pages reallocation: PASS\n");
    return 0;
}
