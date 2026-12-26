// Phase 2 index-key parity proof.
//
// Opens an Access-authored Jet4 database, walks every index leaf entry, and
// recomputes the key bytes from the pointed-at row using encode_index_key().
// The stored entry must match byte-for-byte.  This exercises the value codecs,
// the three collations, nullable columns, descending columns, composite keys,
// GUID byte order, numeric/money/float descriptor rules and binary segments
// against the strongest oracle we have: an index Access itself built.
//
// The default fixture (third_party/jackcess .../V2000/testIndexCodesV2000.mdb)
// contains one indexed table per Jet4 type plus ascending/descending variants.
//
// Usage: jet4_test_indexkeys <database.mdb>
#include "jet4/collation.h"
#include "jet4/database.h"
#include "jet4/index.h"
#include "jet4/index_key.h"
#include "jet4/table.h"
#include "jet4/tdef.h"
#include "jet4/types.h"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace jet4;

namespace {

int g_failures = 0;
int g_checked = 0;
int g_skipped_indexes = 0;
int g_orphans = 0;

void fail(const std::string& what) {
    ++g_failures;
    if (g_failures <= 40) std::fprintf(stderr, "FAIL: %s\n", what.c_str());
}

std::string hex(const std::vector<std::uint8_t>& bytes) {
    std::string out;
    out.reserve(bytes.size() * 2);
    static const char* d = "0123456789abcdef";
    for (std::uint8_t b : bytes) {
        out.push_back(d[b >> 4]);
        out.push_back(d[b & 0x0F]);
    }
    return out;
}

std::vector<std::string> user_tables(Database& db) {
    std::vector<std::string> names;
    auto cat = db.table("MSysObjects");
    if (!cat.ok()) return names;
    auto rows = cat.value().scan_rows();
    if (!rows.ok()) return names;
    const int c_id = cat.value().column_index("Id");
    const int c_name = cat.value().column_index("Name");
    const int c_type = cat.value().column_index("Type");
    const int c_flags = cat.value().column_index("Flags");
    if (c_id < 0 || c_name < 0 || c_type < 0 || c_flags < 0) return names;
    for (const auto& r : rows.value()) {
        auto* id = std::get_if<std::int32_t>(&r.values[c_id]);
        auto* type = std::get_if<std::int16_t>(&r.values[c_type]);
        auto* name = std::get_if<std::string>(&r.values[c_name]);
        auto* flags = std::get_if<std::int32_t>(&r.values[c_flags]);
        if (!id || !type || !name || !flags) continue;
        if (*type != 1) continue;                   // tables only (not queries)
        if ((*flags & 0x80000000u) != 0) continue;  // system objects
        if (name->rfind("MSys", 0) == 0) continue;
        names.push_back(*name);
    }
    return names;
}

bool index_supported(const Table& table, const IndexDef& idx) {
    for (std::uint16_t colnum : idx.column_numbers) {
        const ColumnDef* col = nullptr;
        for (const auto& c : table.def.columns) {
            if (c.column_number == colnum) { col = &c; break; }
        }
        if (col == nullptr) return false;
        if (col->type == 0x0A || col->type == 0x0C) {
            if (!collation_kind(col->sort_order(), col->sort_order_version()).ok()) {
                return false;
            }
        }
        if (col->type == 0x12) return false; // COMPLEX_TYPE is out of scope
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <database.mdb>\n", argv[0]);
        return 2;
    }
    auto opened = Database::open(argv[1]);
    if (!opened) {
        std::fprintf(stderr, "open: %s\n", opened.status().message().c_str());
        return 2;
    }
    Database& db = opened.value();

    for (const std::string& tname : user_tables(db)) {
        auto table_r = db.table(tname);
        if (!table_r) continue;
        Table& table = table_r.value();

        // Live rows keyed by their physical location.
        std::map<std::pair<std::uint32_t, std::uint16_t>, const Row*> rows;
        auto scan = table.scan_rows();
        if (!scan.ok()) {
            fail(tname + ": scan failed: " + scan.status().message());
            continue;
        }
        for (const auto& r : scan.value()) {
            rows[{r.page_number, r.slot_index}] = &r;
        }

        for (const IndexDef& idx : table.def.indexes) {
            if (idx.root_page == 0 || idx.column_numbers.empty()) continue;
            if (!index_supported(table, idx)) {
                ++g_skipped_indexes;
                continue;
            }
            auto entries_r = collect_index_entries(idx.root_page, table.read_page,
                                                   table.def.tdef_page);
            if (!entries_r) {
                fail(tname + "." + idx.name + ": " + entries_r.status().message());
                continue;
            }
            for (const IndexEntry& entry : entries_r.value()) {
                auto it = rows.find({entry.data_page, entry.data_row});
                if (it == rows.end()) {
                    ++g_orphans;
                    continue;
                }
                auto key_r = encode_index_key(table.def, idx, it->second->values);
                if (!key_r) {
                    fail(tname + "." + idx.name + ": encode failed: " +
                         key_r.status().message());
                    continue;
                }
                ++g_checked;
                if (key_r.value() != entry.key) {
                    fail(tname + "." + idx.name + " row " +
                         std::to_string(entry.data_page) + "/" +
                         std::to_string(entry.data_row) + " expected " +
                         hex(entry.key) + " got " + hex(key_r.value()));
                }
            }
        }
    }

    if (g_orphans != 0) {
        fail(std::to_string(g_orphans) + " index entries point at missing rows");
    }
    std::printf("index keys: %d entries checked, %d mismatches, %d indexes skipped\n",
                g_checked, g_failures, g_skipped_indexes);
    return (g_failures == 0 && g_checked > 0) ? 0 : 1;
}
